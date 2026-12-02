/*
 * WheelchairDualSide - Arduino Uno R3 (ATmega328P).
 * Arduino AVR Boards 1.8.6+, SparkFun BNO080 Cortex Based IMU 1.1.12.
 * 착석자 기준. 뒷방향은 장착된 BNO085의 센서 X-Y 평면에서 160도.
 * 왼쪽 JSN: TRIG D11, ECHO D10, VCC 11-V, GND 11-G.
 * 오른쪽 JSN: TRIG D9, ECHO D8, VCC 8-V, GND 8-G.
 * HW-012 입력: L D4, R D6, 입력 GND 5-G. 원본 앰프 전원선은 4-V / 4-G.
 * 스피커는 각각 LOUT+/LOUT-, ROUT+/ROUT-. BNO085: SDA A4, SCL A5.
 * 외부 5V로 앰프 전원을 분리했다면 기존 쉴드 5V와 병렬 연결하지 않는다.
 *
 * USB 115200: STATE,REVERSE,seq,m/s^2 once per 10 s camera event.
 * STATE,FORWARD is the receiver's idle label. No wheel velocity is measured.
 * The two independent distance alarms continue during IMU calibration/faults.
 */
#include <Arduino.h>
#include <Wire.h>
#include <SparkFun_BNO080_Arduino_Library.h>
#include <avr/interrupt.h>
#include <util/atomic.h>
#include <math.h>

#if !defined(__AVR_ATmega328P__)
#error "Select Arduino Uno (ATmega328P). The echo ISR uses PORTB."
#endif

constexpr uint8_t TRIG[2] = {11, 9};
constexpr uint8_t ECHO[2] = {10, 8};
constexpr uint8_t AUDIO[2] = {4, 6}; // Original left/right audio input pins.
constexpr int FIXED_LEFT_CM = 150;   // 1.5 m warning threshold; allowed: 50..200 cm
constexpr int FIXED_RIGHT_CM = 150;
constexpr bool SEND_IMU_DEBUG = true; // IMU diagnostic lines; disable after tuning
constexpr bool SEND_DISTANCE_JSON = true; // false for STATE/INFO-only Pi apps

constexpr uint32_t PING_INTERVAL_MS = 100; // Alternate heads; 200 ms per head
constexpr uint32_t ECHO_TIMEOUT_US = 40000;
constexpr uint32_t DISTANCE_MAX_AGE_MS = 500;
constexpr uint32_t SENSOR_REPORT_INTERVAL_MS = 500;
constexpr uint8_t NO_SENSOR = 255;
static_assert(FIXED_LEFT_CM >= 50 && FIXED_LEFT_CM <= 200 &&
              FIXED_RIGHT_CM >= 50 && FIXED_RIGHT_CM <= 200,
              "Set each warning threshold between 50 and 200 cm");
static_assert(ECHO[0] == 10 && ECHO[1] == 8, "Uno requires D10/D8 for this echo ISR");

constexpr float REAR_CENTER_DEG = 160.0F;
constexpr float REAR_HALF_DEG = 30.0F;
constexpr float MIN_PLANAR_MPS2 = 0.30F;
// Front pulses only guard against a later braking pulse. They never start the camera.
constexpr float FORWARD_MIN_MPS2 = 0.20F;
constexpr float FORWARD_HALF_DEG = 45.0F;
constexpr uint32_t FORWARD_CONFIRM_MS = 80;
constexpr float QUIET_MPS2 = 0.12F;
constexpr float FILTER_TAU_MS = 90.0F; // 20 ms reports give alpha ~0.18.
constexpr uint32_t CONFIRM_MS = 100;
constexpr uint32_t HOLD_MS = 10000;
constexpr uint32_t REARM_MS = 300;
constexpr uint32_t SAMPLE_MS = 20;
constexpr uint32_t MAX_CONTIGUOUS_MS = 60;
constexpr uint32_t IMU_STALE_MS = 250;
constexpr uint32_t RETRY_MS = 2000;
constexpr uint16_t BIAS_SAMPLES = 150;
constexpr float CAL_MAX_MPS2 = 0.25F; // Bench starting value; applies to 3D linear acceleration.
constexpr float GRAVITY = 9.80665F;
static_assert(REAR_CENTER_DEG >= 0 && REAR_CENTER_DEG < 360 &&
              REAR_HALF_DEG > 0 && REAR_HALF_DEG < 90, "Invalid rear cone");

enum class MotionHint : uint8_t {
  Unclassified, ForwardPulse, ForwardBrake, ReversePulse, ReverseBrake
};

// Measures consecutive fresh samples meeting one condition. Uses wrap-safe time.
struct Dwell {
  bool counting = false;
  uint32_t since = 0;
  bool met(bool condition, uint32_t now, uint32_t required) {
    if (!condition) {
      counting = false;
      return false;
    }
    if (!counting) {
      counting = true;
      since = now;
    }
    return now - since >= required;
  }
};

struct CameraTrigger {
  float fx = 0, fy = 0, strength = 0, angle = 0;
  bool rearEvidence = false, window = false, armed = true;
  uint32_t startedAt = 0, events = 0;
  MotionHint hint = MotionHint::Unclassified;
  Dwell front, rear, quiet;

  void clearEvidence() {
    fx = fy = strength = angle = 0;
    rearEvidence = false;
    front.counting = rear.counting = quiet.counting = false;
  }

  bool expire(uint32_t now) {
    if (!window || now - startedAt < HOLD_MS) return false;
    window = false;
    quiet.counting = false; // A new event needs quiet samples AFTER the deadline.
    return true;
  }

  bool sample(uint32_t now, float x, float y, uint32_t gap) {
    if (gap > MAX_CONTIGUOUS_MS) {
      clearEvidence();
      armed = false;
    }
    const float dt = gap > MAX_CONTIGUOUS_MS ? SAMPLE_MS : gap;
    const float alpha = dt / (FILTER_TAU_MS + dt);
    fx += alpha * (x - fx);
    fy += alpha * (y - fy);
    strength = sqrtf(fx * fx + fy * fy);
    angle = atan2f(fy, fx) * RAD_TO_DEG;
    if (angle < 0) angle += 360;
    float error = fabsf(angle - REAR_CENTER_DEG);
    if (error > 180) error = 360 - error;
    rearEvidence = strength >= MIN_PLANAR_MPS2 && error <= REAR_HALF_DEG;
    const bool frontEvidence = strength >= FORWARD_MIN_MPS2 &&
                               error >= 180.0F - FORWARD_HALF_DEG;
    const bool forwardPulse = front.met(frontEvidence, now, FORWARD_CONFIRM_MS);
    const bool rearPulse = rear.met(rearEvidence, now, CONFIRM_MS);
    const bool settled = quiet.met(strength <= QUIET_MPS2, now, REARM_MS);

    // Low acceleration alone also occurs during coasting. Retain a forward
    // launch across any duration of coasting until its braking pulse is seen.
    if (settled) {
      if (hint == MotionHint::ForwardBrake || hint == MotionHint::ReverseBrake ||
          (hint == MotionHint::ReversePulse && !window))
        hint = MotionHint::Unclassified;
      if (!window) armed = true;
    }
    if (forwardPulse) {
      const bool brakingReverse = hint == MotionHint::ReversePulse ||
                                  hint == MotionHint::ReverseBrake;
      hint = brakingReverse ? MotionHint::ReverseBrake : MotionHint::ForwardPulse;
    }
    if (!rearPulse) return false;
    if (hint == MotionHint::ForwardPulse || hint == MotionHint::ForwardBrake) {
      hint = MotionHint::ForwardBrake;
      return false;
    }
    const bool newLaunch = hint == MotionHint::Unclassified;
    hint = MotionHint::ReversePulse;
    if (!newLaunch || window || !armed) return false;
    window = true;
    armed = false;
    startedAt = now;
    ++events;
    return true;
  }

  uint32_t remaining(uint32_t now) const {
    const uint32_t elapsed = now - startedAt;
    return window && elapsed < HOLD_MS ? HOLD_MS - elapsed : 0;
  }
};

CameraTrigger motion;
BNO080 bno;
enum class ImuPhase : uint8_t { Missing, Retry, Calibrating, Ready };
ImuPhase phase = ImuPhase::Missing;
uint8_t bnoAddress = 0;
uint16_t biasCount = 0;
float biasX = 0, biasY = 0, biasZ = 0, zCorrected = 0;
uint32_t lastSampleMs = 0, lastPollMs = 0, retryAtMs = 0, lastCalNoticeMs = 0;
uint32_t sequenceNumber = 0, lastStateMs = 0, lastDebugMs = 0, lastJsonMs = 0;

float distanceCm[2] = {-1.0F, -1.0F};
const int limitCm[2] = {FIXED_LEFT_CM, FIXED_RIGHT_CM};
uint32_t measuredAt[2] = {0, 0};
uint32_t lastPingMs = 0, pingStartUs = 0;
uint8_t nextSensor = 0, pingSensor = NO_SENSOR;
int8_t activeAudio = -1;

// UNO D10=PB2 and D8=PB0. A pin-change interrupt timestamps ECHO edges,
// so missing echoes never block the main loop for pulseIn()'s 40 ms timeout.
const uint8_t ECHO_MASK[2] = {_BV(PB2), _BV(PB0)};
volatile uint8_t activeEcho = NO_SENSOR, previousPortB = 0;
volatile bool echoRiseSeen = false, echoComplete = false;
volatile uint32_t echoRiseUs = 0, echoDurationUs = 0, echoFinishedUs = 0;

ISR(PCINT0_vect) {
  const uint8_t port = PINB;
  const uint8_t changed = port ^ previousPortB;
  previousPortB = port;
  const uint8_t sensor = activeEcho;
  if (sensor > 1 || !(changed & ECHO_MASK[sensor])) return;
  const uint32_t nowUs = micros();
  if (port & ECHO_MASK[sensor]) {
    if (!echoRiseSeen) {
      echoRiseUs = nowUs;
      echoRiseSeen = true;
    }
  } else if (echoRiseSeen) {
    echoDurationUs = nowUs - echoRiseUs;
    echoFinishedUs = nowUs;
    echoComplete = true;
    activeEcho = NO_SENSOR;
  }
}

void setupEchoCapture() {
  ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
    previousPortB = PINB;
    PCMSK0 |= _BV(PCINT2) | _BV(PCINT0);
    PCIFR = _BV(PCIF0); // Clear a pending interrupt before enabling the group.
    PCICR |= _BV(PCIE0);
  }
}

void startPing(uint8_t sensor) {
  digitalWrite(TRIG[sensor], LOW);
  delayMicroseconds(2);
  ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
    echoRiseSeen = false;
    echoComplete = false;
    activeEcho = sensor;
  }
  pingSensor = sensor;
  pingStartUs = micros();
  digitalWrite(TRIG[sensor], HIGH);
  delayMicroseconds(20);
  digitalWrite(TRIG[sensor], LOW);
}

void finishPing(float cm, uint32_t nowMs) {
  const uint8_t sensor = pingSensor;
  ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
    activeEcho = NO_SENSOR;
    echoComplete = false;
    echoRiseSeen = false;
  }
  distanceCm[sensor] = cm;
  measuredAt[sensor] = nowMs;
  pingSensor = NO_SENSOR;
}

void updateUltrasonic(uint32_t nowMs) {
  if (pingSensor != NO_SENSOR) {
    const bool timedOut = static_cast<uint32_t>(micros() - pingStartUs) >= ECHO_TIMEOUT_US;
    bool complete;
    uint32_t duration, finishedUs;
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
      complete = echoComplete;
      duration = echoDurationUs;
      finishedUs = echoFinishedUs;
    }
    if (complete) {
      const float cm = duration * 0.0343F / 2.0F;
      finishPing(static_cast<uint32_t>(finishedUs - pingStartUs) <= ECHO_TIMEOUT_US &&
                   duration <= ECHO_TIMEOUT_US && cm >= 25.0F && cm <= 600.0F
                   ? cm : -1.0F, nowMs);
    } else if (timedOut) {
      finishPing(-1.0F, nowMs);
    }
  }
  if (pingSensor == NO_SENSOR &&
      static_cast<uint32_t>(nowMs - lastPingMs) >= PING_INTERVAL_MS) {
    lastPingMs = nowMs;
    startPing(nextSensor);
    nextSensor ^= 1;
  }
}

bool validDistance(uint8_t sensor, uint32_t nowMs) {
  return distanceCm[sensor] >= 25.0F &&
         static_cast<uint32_t>(nowMs - measuredAt[sensor]) <= DISTANCE_MAX_AGE_MS;
}

void updateSound(uint32_t nowMs) {
  const bool left = validDistance(0, nowMs) && distanceCm[0] <= limitCm[0];
  const bool right = validDistance(1, nowMs) && distanceCm[1] <= limitCm[1];
  int8_t chosen = -1;
  if (left && right) {
    chosen = (nowMs / 250UL) % 2UL; // UNO tone() drives one channel at a time.
  } else if (left || right) {
    const uint8_t index = left ? 0 : 1;
    if (distanceCm[index] <= 40.0F) chosen = index;
    else {
      const long period = map(static_cast<long>(distanceCm[index]),
                              40, limitCm[index], 180, 1000);
      if (nowMs % static_cast<uint32_t>(period) < 90) chosen = index;
    }
  }
  if (chosen != activeAudio) {
    if (activeAudio >= 0) noTone(AUDIO[activeAudio]);
    activeAudio = chosen;
    if (activeAudio >= 0) tone(AUDIO[activeAudio], activeAudio == 0 ? 1800 : 2200);
  }
  digitalWrite(LED_BUILTIN, left || right ? HIGH : LOW);
}

void sendState(bool reverse) {
  Serial.print(reverse ? F("STATE,REVERSE,") : F("STATE,FORWARD,"));
  Serial.print(sequenceNumber++);
  Serial.print(',');
  Serial.println(reverse ? motion.strength : 0.0F, 3);
  lastStateMs = millis();
}

bool addressResponds(uint8_t address) {
  Wire.beginTransmission(address);
  return Wire.endTransmission() == 0;
}

void clearBias() {
  biasCount = 0;
  biasX = biasY = biasZ = 0;
}

void startCalibration() {
  bno.enableLinearAccelerometer(SAMPLE_MS);
  clearBias();
  motion.clearEvidence();
  motion.hint = MotionHint::Unclassified;
  zCorrected = 0;
  phase = ImuPhase::Calibrating;
  lastSampleMs = lastCalNoticeMs = millis();
  Serial.println(F("INFO,CALIBRATING_KEEP_STILL"));
}

void failIMU() {
  phase = ImuPhase::Retry;
  retryAtMs = millis();
  motion.clearEvidence();
  motion.armed = false;
  Serial.println(F("ERROR,BNO_DATA_LOST_DISTANCE_ALARM_ACTIVE"));
}

void updateIMU() {
  uint32_t now = millis();
  if (motion.expire(now)) {
    Serial.println(F("INFO,REVERSE_RESET_10S"));
    if (phase == ImuPhase::Ready) sendState(false);
  }
  if (phase == ImuPhase::Missing) return;
  if (phase == ImuPhase::Retry) {
    if (now - retryAtMs < RETRY_MS) return;
    retryAtMs = now;
    if (addressResponds(bnoAddress)) {
      bno.hasReset();
      startCalibration();
    }
    return;
  }
  if (now - lastPollMs < 5) return;
  lastPollMs = now;
  Wire.clearWireTimeoutFlag();
  if (!addressResponds(bnoAddress)) {
    failIMU();
    return;
  }
  const uint16_t report = bno.getReadings();
  now = millis();
  const uint32_t gap = now - lastSampleMs;
  const uint32_t maxAge = phase == ImuPhase::Calibrating ? 1000UL : IMU_STALE_MS;
  if (bno.hasReset() || Wire.getWireTimeoutFlag() || gap > maxAge) {
    failIMU();
    return;
  }
  if (report != SENSOR_REPORTID_LINEAR_ACCELERATION) return;
  const float x = bno.getLinAccelX(), y = bno.getLinAccelY(), z = bno.getLinAccelZ();
  if (!isfinite(x) || !isfinite(y) || !isfinite(z)) {
    failIMU();
    return;
  }
  lastSampleMs = now;
  if (phase == ImuPhase::Calibrating) {
    if (gap > MAX_CONTIGUOUS_MS || x*x + y*y + z*z > CAL_MAX_MPS2 * CAL_MAX_MPS2) {
      clearBias();
    } else {
      biasX += x; biasY += y; biasZ += z;
      if (++biasCount == BIAS_SAMPLES) {
        biasX /= BIAS_SAMPLES; biasY /= BIAS_SAMPLES; biasZ /= BIAS_SAMPLES;
        phase = ImuPhase::Ready;
        Serial.println(F("READY,BNO085_DUAL_SIDE"));
        if (!motion.window) sendState(false);
      }
    }
    if (phase == ImuPhase::Calibrating && now - lastCalNoticeMs >= 10000) {
      lastCalNoticeMs = now;
      Serial.println(F("INFO,WAITING_FOR_STILL_CALIBRATION"));
    }
    return;
  }
  zCorrected = z - biasZ;
  if (motion.sample(now, x - biasX, y - biasY, gap)) sendState(true);
}

void printNullable(float value, bool valid) {
  if (valid) Serial.print(value, 2);
  else Serial.print(F("null"));
}

void reportSensors(uint32_t now) {
  const bool ready = phase == ImuPhase::Ready;
  const bool evidence = ready && motion.rearEvidence && motion.window;
  Serial.print(F("{\"type\":\"wheelchair_jsn_v1\",\"left_cm\":"));
  printNullable(distanceCm[0], validDistance(0, now));
  Serial.print(F(",\"right_cm\":")); printNullable(distanceCm[1], validDistance(1, now));
  Serial.print(F(",\"left_limit_cm\":")); Serial.print(limitCm[0]);
  Serial.print(F(",\"right_limit_cm\":")); Serial.print(limitCm[1]);
  Serial.print(F(",\"imu_ok\":")); Serial.print(ready ? 1 : 0);
  Serial.print(F(",\"ax_g\":")); printNullable(evidence ? motion.fx / GRAVITY : 0, ready);
  Serial.print(F(",\"ay_g\":")); printNullable(evidence ? motion.fy / GRAVITY : 0, ready);
  Serial.print(F(",\"az_g\":")); printNullable(evidence ? zCorrected / GRAVITY : 0, ready);
  Serial.print(F(",\"state\":\""));
  Serial.print(!ready ? F("FAULT") : motion.window ? F("REVERSE") : F("FORWARD"));
  Serial.print(F("\",\"angle_deg\":")); printNullable(evidence ? motion.angle : 0, ready);
  Serial.print(F(",\"rear_evidence\":")); Serial.print(ready && motion.rearEvidence ? 1 : 0);
  Serial.print(F(",\"reverse_window_ms\":")); Serial.print(motion.remaining(now));
  Serial.print(F(",\"reverse_event\":")); Serial.print(motion.events);
  Serial.println(F(",\"accel_mode\":\"linear_xy_gated\",\"pot_mode\":0}"));
}

void reportDebug() {
  if (phase != ImuPhase::Ready) return;
  Serial.print(F("IMU,x=")); Serial.print(motion.fx, 2);
  Serial.print(F(",y=")); Serial.print(motion.fy, 2);
  Serial.print(F(",z=")); Serial.print(zCorrected, 2);
  Serial.print(F(",a=")); Serial.print(motion.strength, 2);
  Serial.print(F(",deg=")); Serial.print(motion.strength >= 0.05F ? motion.angle : -1.0F, 0);
  Serial.print(F(",rear=")); Serial.print(motion.rearEvidence ? 1 : 0);
  Serial.print(F(",brake=")); Serial.print(motion.hint == MotionHint::ForwardBrake ? 1 : 0);
  Serial.print(F(",fwd_seen=")); Serial.print(motion.hint == MotionHint::ForwardPulse ? 1 : 0);
  Serial.print(F(",arm=")); Serial.print(motion.armed ? 1 : 0);
  Serial.print(F(",R=")); Serial.println(motion.window ? 1 : 0);
}

void setup() {
  Serial.begin(115200);
  Serial.println(F("INFO,DUAL_SIDE,LEFT_11_10_4,RIGHT_9_8_6,REAR160,HOLD_10S"));
  pinMode(LED_BUILTIN, OUTPUT);
  for (uint8_t i = 0; i < 2; ++i) {
    pinMode(TRIG[i], OUTPUT); digitalWrite(TRIG[i], LOW);
    pinMode(ECHO[i], INPUT);
    pinMode(AUDIO[i], OUTPUT); digitalWrite(AUDIO[i], LOW);
  }
  setupEchoCapture();
  Wire.begin();
  Wire.setClock(100000);
  Wire.setWireTimeout(25000, true);
  for (uint8_t address = 0x4A; address <= 0x4B; ++address) {
    if (!addressResponds(address) || !bno.begin(address, Wire)) continue;
    bnoAddress = address;
    bno.hasReset();
    startCalibration();
    break;
  }
  if (phase == ImuPhase::Missing)
    Serial.println(F("ERROR,BNO_INIT_FAILED_DISTANCE_ONLY_CHECK_WIRING_AND_RESET"));
  lastPingMs = millis() - PING_INTERVAL_MS;
}

void loop() {
  updateUltrasonic(millis());
  updateIMU();
  const uint32_t now = millis();
  updateUltrasonic(now);
  updateSound(now);
  if (phase == ImuPhase::Ready && !motion.window && now - lastStateMs >= 200) sendState(false);
  if (SEND_IMU_DEBUG && now - lastDebugMs >= 100) {
    lastDebugMs = now;
    reportDebug();
  }
  if (SEND_DISTANCE_JSON && now - lastJsonMs >= SENSOR_REPORT_INTERVAL_MS) {
    lastJsonMs = now;
    reportSensors(now);
  }
}
