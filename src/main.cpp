// Factory-floor safety monitor - v6 step 2b (sensor-fault detection: vibration, gas, temperature)
//
//   hardware timer (400 Hz) --> ISR --taps--> vibTask (core 1) --> buffer --> RMS
//
//   tempTask  --+
//   vibTask   --+--> readingQueue --> alertTask --> buzzer, LED
//   gasTask   --+                         |
//                                         v  (writes, under mutex)
//                                  shared "status"
//                                         |  (reads, under mutex)
//                          +--------------+--------------+
//                          v                             v
//                     reportTask --> Serial         webTask (core 0) --> phone
//                                                     "/"     -> dashboard page (sent once)
//                                                     "/data" -> JSON numbers (every 1 s)
//
// Lines marked [S1]..[S4] were added in v4, [W1]..[W4] in v5, [D1] in v6 step 1,
// [F1] in v6 step 2a (vibration fault), [F2] gas fault and [F3] temperature fault in step 2b.

#include <Arduino.h>
#include <Wire.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <WiFi.h>                    // [W1]
#include <WebServer.h>               // [W2] built into the ESP32 core, no lib_deps needed
#include <esp_system.h>              // [W4] for esp_reset_reason()
#include "dashboard.h"               // [D1] the phone page (keep dashboard.h where it already is)

// ---------- Pins ----------
#define PIN_DS18B20   4
#define PIN_MQ5_AO    34          // ADC1 pin: still works with Wi-Fi on (ADC2 pins do not)
#define PIN_BUZZER    25
#define PIN_LED       2
// I2C: SDA = 21, SCL = 22

// ---------- Wi-Fi Access Point ----------
const char *AP_SSID = "safety_monitor";   // [W1] network name your phone will see
const char *AP_PASS = "safety123";        // [W1] at least 8 characters, or the AP won't start

// ---------- ADXL345 registers ----------
#define ADXL_ADDR        0x53
#define REG_DEVID        0x00
#define REG_BW_RATE      0x2C   // [S2] "how many times per second to measure"
#define REG_POWER_CTL    0x2D
#define REG_DATA_FORMAT  0x31
#define REG_DATAX0       0x32
#define ADXL_LSB_G       0.0039f

// ---------- Vibration sampling ----------
#define SAMPLE_PERIOD_US  2500  // [S1] 2500 us per beat = 400 beats per second
#define RMS_N             256   // [S3] samples per RMS window (256 / 400 = 0.64 s)

// ---------- Thresholds: copy YOUR tuned values ----------
const float    TEMP_LIMIT_C      = 40.0f;
const int      GAS_LIMIT_ADC     = 1600;
const uint32_t MQ5_WARMUP_MS     = 30000;
// [S4] Vibration alarm uses RMS. Set this BETWEEN your measured
//      "board still" rms and "continuous shaking" rms (see the Serial rms: value).
const float    VIBRATION_LIMIT_G_RMS = 0.05f;
const uint8_t  VIB_DEBOUNCE_N        = 3;   // [S4] windows in a row (3 x 0.64 s = ~2 s)
const uint8_t  VIB_FAIL_LIMIT        = 5;        // [F1] failed reads in a row = fault
const float    VIB_MIN_RMS           = 0.001f;   // [F1] below this = sensor frozen (a healthy one reads ~0.0105)
const int      GAS_MIN_ADC           = 50;       // [F2] below this = wire off / no power (clean air reads ~435)
const float    TEMP_MIN_C            = -55.0f;   // [F3] DS18B20 can't measure below this (-127 = "no answer")
const float    TEMP_MAX_C            = 125.0f;   // [F3] ... or above this
const float    TEMP_POWERON_C        = 85.0f;    // [F3] value the DS18B20 holds right after power-on, not a real reading
const uint8_t  SENSOR_FAIL_LIMIT     = 3;        // [F2][F3] bad readings in a row = fault
const char     *bootReason = "unknown";   // [W4] why the board last started - written once, in setup()

// ---------- Shared objects ----------
enum SensorId : uint8_t { SENSOR_TEMP, SENSOR_VIB, SENSOR_GAS };

struct Reading {
  SensorId id;
  float    value;
};

// Latest state of the whole system. Several fields must stay consistent
// with each other, so they are always read and written together.
struct SystemStatus {
  float    temp;
  float    vib;
  int      gas;
  bool     tempAlarm;
  bool     gasAlarm;
  bool     vibAlarm;
  bool     alarm;
  bool     tempFault;    // [F3] true = temperature sensor not working
  bool     gasFault;     // [F2] true = gas sensor not working
  bool     vibFault;     // [F1] true = vibration sensor not working
  uint32_t updatedMs;
};

QueueHandle_t     readingQueue;   // sensor tasks -> alert task
SemaphoreHandle_t statusMutex;    // protects `status`
SystemStatus      status = { NAN, 0, 0, false, false, false, false, false, false, false, 0 };   // [F2][F3] seven "false" now

TaskHandle_t hTemp = NULL, hVib = NULL, hGas = NULL, hAlert = NULL, hReport = NULL, hWeb = NULL;   // [W2] hWeb

OneWire oneWire(PIN_DS18B20);
DallasTemperature tempSensor(&oneWire);

bool  adxlOk = false;
float adxlBaseline = 1.0f;

// ---------- Timer + counters ----------
// Single-writer rule: each variable is written by ONE place only, read by others.
hw_timer_t       *vibTimer  = NULL;   // [S1] handle to the hardware timer
volatile uint32_t isrCount  = 0;      // [S1] beats        - written only by the ISR
volatile uint32_t vibReads  = 0;      // [S2] reads done   - written only by vibTask
volatile uint32_t vibMissed = 0;      // [S2] beats missed - written only by vibTask
volatile bool     vibSensorBad = false;   // [F1] true = sensor broken/frozen - written only by vibTask
volatile uint32_t vibErrors    = 0;       // [F1] failed I2C reads - written only by vibTask

// ---------- RMS buffers ----------
// [S3] GLOBAL, not inside vibTask: 3 x 256 x 4 bytes = 3 KB would overflow vibTask's stack.
float bufX[RMS_N];
float bufY[RMS_N];
float bufZ[RMS_N];
volatile float vibRms = 0;          // [S3] latest RMS in g - written only by vibTask

// ---------- Web server ----------
WebServer server(80);             // [W2] 80 = the standard port for web pages
char jsonBuf[512];                // [D1] GLOBAL: the numbers sent to the page (~265 chars)
                                  //      written only by webTask (single-writer rule)

// ---------- Timer ISR: runs 400 times per second, must be tiny ----------
// Must be ABOVE setup() (setup uses its name) and BELOW hVib (it uses hVib).
void IRAM_ATTR onVibTimer() {
  isrCount = isrCount + 1;                 // [S1] count the beat

  BaseType_t woken = pdFALSE;              // [S2] "did I wake a more important task?" - starts as no
  vTaskNotifyGiveFromISR(hVib, &woken);    // [S2] tap vibTask (FromISR version: never waits)
  portYIELD_FROM_ISR(woken);               // [S2] if yes, switch to vibTask as soon as ISR ends
}

// ---------- ADXL345 helpers (raw I2C register access) ----------
void adxlWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(ADXL_ADDR);
  Wire.write(reg);
  Wire.write(val);
  Wire.endTransmission();
}

uint8_t adxlRead(uint8_t reg) {
  Wire.beginTransmission(ADXL_ADDR);
  Wire.write(reg);
  Wire.endTransmission(false);
  Wire.requestFrom((uint8_t)ADXL_ADDR, (uint8_t)1);
  return Wire.read();
}

bool adxlBegin() {
  Wire.beginTransmission(ADXL_ADDR);
  if (Wire.endTransmission() != 0) return false;
  if (adxlRead(REG_DEVID) != 0xE5) return false;
  adxlWrite(REG_DATA_FORMAT, 0x08);
  adxlWrite(REG_BW_RATE, 0x0C);            // [S2] 0x0C = measure 400 times per second
  adxlWrite(REG_POWER_CTL, 0x08);          // start measuring (keep this LAST)
  return true;
}

// Still used by setup() to measure the baseline at boot.
float adxlMagnitudeG() {
  Wire.beginTransmission(ADXL_ADDR);
  Wire.write(REG_DATAX0);
  Wire.endTransmission(false);
  Wire.requestFrom((uint8_t)ADXL_ADDR, (uint8_t)6);
  uint8_t b[6];
  for (int i = 0; i < 6; i++) b[i] = Wire.read();
  int16_t x = (int16_t)((b[1] << 8) | b[0]);
  int16_t y = (int16_t)((b[3] << 8) | b[2]);
  int16_t z = (int16_t)((b[5] << 8) | b[4]);
  float gx = x * ADXL_LSB_G, gy = y * ADXL_LSB_G, gz = z * ADXL_LSB_G;
  return sqrtf(gx * gx + gy * gy + gz * gz);
}

// [S3] ONE reading, three answers. A function can only `return` one value,
//      so the caller passes the ADDRESSES of 3 variables and we fill them in.
bool adxlReadXYZ(float *gx, float *gy, float *gz) {        // [F1] was void: now answers "did it work?"
  Wire.beginTransmission(ADXL_ADDR);       // [S3 fix] start talking to the ADXL345
  Wire.write(REG_DATAX0);                  // "start reading from register 0x32"
  Wire.endTransmission(false);
  int got = Wire.requestFrom((uint8_t)ADXL_ADDR, (uint8_t)6);   // [F1] keep the answer: how many bytes came?
  if (got != 6) return false;                                   // [F1] failed: stop here
  uint8_t b[6];
  for (int i = 0; i < 6; i++) b[i] = Wire.read();
  int16_t x = (int16_t)((b[1] << 8) | b[0]);
  int16_t y = (int16_t)((b[3] << 8) | b[2]);
  int16_t z = (int16_t)((b[5] << 8) | b[4]);
  *gx = x * ADXL_LSB_G;                    // * = "put the value at that address"
  *gy = y * ADXL_LSB_G;
  *gz = z * ADXL_LSB_G;
  return true;                             // [F1] good reading
}

// [S3] RMS of ONE axis, with the DC part (gravity + sensor offset) removed.
//      buf is a pointer to the first number of the array - nothing is copied.
float axisRms(const float *buf, int n) {
  // 1. mean = the "resting value" (gravity on this axis)
  float sum = 0;
  for (int i = 0; i < n; i++) sum = sum + buf[i];
  float mean = sum / n;

  // 2. average of the squares, after removing the mean
  float sq = 0;
  for (int i = 0; i < n; i++) {
    float ac = buf[i] - mean;              // only the shaking part
    sq = sq + ac * ac;                     // square: + and - both count
  }

  // 3. square root brings the units back to g
  return sqrtf(sq / n);
}

int readGas() {
  long sum = 0;
  for (int i = 0; i < 16; i++) {
    sum += analogRead(PIN_MQ5_AO);
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  return sum / 16;
}

void sendReading(SensorId id, float value) {
  Reading r = { id, value };
  xQueueSend(readingQueue, &r, 0);
}

// ---------- Sensor tasks ----------
void tempTask(void *pv) {
  for (;;) {
    tempSensor.requestTemperatures();
    float t = tempSensor.getTempCByIndex(0);   // [F3] keep the value so we can check it
    sendReading(SENSOR_TEMP, t);               // [F3] send it even if bad: alertTask decides
    if (t < TEMP_MIN_C) tempSensor.begin();    // [F3] no answer: search the wire again, so it can recover
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// [S2] vibTask is woken by the timer: one read per beat, 400 reads per second.
void vibTask(void *pv) {
  uint32_t idx   = 0;    // [S3] next buffer slot to fill (0..255)
  uint8_t  fails = 0;    // [F1] failed reads IN A ROW (before the loop!)

  for (;;) {
    // 1. Sleep until the ISR taps us. Returns how many taps were waiting (normally 1).
    uint32_t taps = ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    // 2. More than 1 tap means beats went by while we were busy.
    vibMissed = vibMissed + (taps - 1);

    // 3. [S3] ONE read per beat, X, Y and Z separately.
    float gx, gy, gz;
    if (!adxlReadXYZ(&gx, &gy, &gz)) {        // [F1] did the read fail?
      vibErrors = vibErrors + 1;              // [F1] count it
      fails = fails + 1;                      // [F1]
      if (fails >= VIB_FAIL_LIMIT) {          // [F1] 5 in a row: real fault
        vibSensorBad = true;                  // [F1]
        while (!adxlBegin()) {                // [F1] try to restart the sensor
          vTaskDelay(pdMS_TO_TICKS(1000));    // [F1] not back yet: wait 1 s, try again
        }
        ulTaskNotifyTake(pdTRUE, 0);          // [F1] throw away the taps from the wait
        fails = 0;                            // [F1]
        idx   = 0;                            // [F1] start a fresh window
      }
      continue;                               // [F1] skip the rest, go wait for the next beat
    }
    fails = 0;                                // [F1] good read: the "in a row" is broken
    vibReads = vibReads + 1;

    // 4. [S3] Store it in the next slot.
    bufX[idx] = gx;
    bufY[idx] = gy;
    bufZ[idx] = gz;
    idx = idx + 1;

    // 5. [S3] Buffer full (every 256 beats = 0.64 s): compute RMS, start again.
    if (idx == RMS_N) {
      float rx = axisRms(bufX, RMS_N);
      float ry = axisRms(bufY, RMS_N);
      float rz = axisRms(bufZ, RMS_N);
      float total = sqrtf(rx * rx + ry * ry + rz * rz);   // combine the 3 axes
      vibRms = total;                                // for the report print
      if (total < VIB_MIN_RMS) {                     // [F1] too quiet to be real: frozen
        vibSensorBad = true;                         // [F1]
        adxlBegin();                                 // [F1] set it up again (it may be in standby)
      } else {                                       // [F1]
        vibSensorBad = false;                        // [F1] healthy window: clear the fault
        sendReading(SENSOR_VIB, total);              // [S4] the alarm gets RMS, once per window
      }                                              // [F1]
      idx = 0;                                       // without this: buffer overflow!
    }
  }
}

void gasTask(void *pv) {
  for (;;) {
    sendReading(SENSOR_GAS, (float)readGas());
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

// ---------- Alert task: decides alarms, drives buzzer and LED, publishes status ----------
void alertTask(void *pv) {
  float temp = NAN, vib = 0, gas = 0;
  Reading r;
  uint8_t vibHigh = 0;     // [S4] RMS windows IN A ROW above the limit (before the loop!)
  uint8_t gasBad  = 0;     // [F2] bad gas readings IN A ROW
  uint8_t tempBad = 0;     // [F3] bad temperature readings IN A ROW

  for (;;) {
    if (xQueueReceive(readingQueue, &r, pdMS_TO_TICKS(200)) == pdTRUE) {
      // [F3] Temperature: keep only believable values. A bad one is counted, NOT stored,
      //      so `temp` stays at the last good value.
      if (r.id == SENSOR_TEMP) {
        bool bad = r.value < TEMP_MIN_C || r.value > TEMP_MAX_C || r.value == TEMP_POWERON_C;   // [F3]
        if (bad) {                                                    // [F3]
          if (tempBad < SENSOR_FAIL_LIMIT) tempBad = tempBad + 1;     // [F3] saturate, like vibHigh
        } else {                                                      // [F3]
          tempBad = 0;                                                // [F3] "in a row" is broken
          temp = r.value;                                             // [F3] store good values only
        }
      }

      // [F2] Gas: too LOW means broken. Too HIGH is never called a fault - it must stay an ALARM.
      if (r.id == SENSOR_GAS) {
        gas = r.value;
        if (gas < GAS_MIN_ADC) {                                      // [F2]
          if (gasBad < SENSOR_FAIL_LIMIT) gasBad = gasBad + 1;        // [F2]
        } else {                                                      // [F2]
          gasBad = 0;                                                 // [F2]
        }
      }

      // [S4] Count ONLY when a vibration message arrives (once per window).
      if (r.id == SENSOR_VIB) {
        vib = r.value;
        if (vib > VIBRATION_LIMIT_G_RMS) {
          // saturate at 3: a uint8_t would wrap 255 -> 0 and switch the alarm OFF mid-fault
          if (vibHigh < VIB_DEBOUNCE_N) vibHigh = vibHigh + 1;
        } else {
          vibHigh = 0;                       // the "in a row" is broken
        }
      }
    }

    bool vibFault = !adxlOk || vibSensorBad;   // [F1] note the ! : fault = NOT ok, or gone bad later
    if (vibFault) vibHigh = 0;                 // [F1] can't trust the old count
    bool gasFault  = gasBad  >= SENSOR_FAIL_LIMIT;   // [F2]
    bool tempFault = tempBad >= SENSOR_FAIL_LIMIT;   // [F3]
    bool anyFault  = vibFault || gasFault || tempFault;   // [F2][F3]

    bool warm      = millis() > MQ5_WARMUP_MS;
    // [F3] Uses the last GOOD value. If a fire burns through the wire at 60 C, the alarm stays ON.
    bool tempAlarm = !isnan(temp) && temp > TEMP_LIMIT_C;
    bool gasAlarm  = warm && gas > GAS_LIMIT_ADC;
    bool vibAlarm  = adxlOk && vibHigh >= VIB_DEBOUNCE_N;   // [S4] debounced
    bool alarm     = tempAlarm || gasAlarm || vibAlarm;

    // [F1] ALARM = on all the time.  FAULT = short beep every 3 s.  OK = silent.
    bool beep = anyFault && (millis() % 3000 < 300);   // [F2][F3] any broken sensor beeps
    digitalWrite(PIN_LED, alarm || beep);              // [F1]
    digitalWrite(PIN_BUZZER, alarm || beep);           // [F1]

    // Build the whole snapshot first, OUTSIDE the lock ...
    SystemStatus s = { temp, vib, (int)gas, tempAlarm, gasAlarm, vibAlarm, alarm,
                       tempFault, gasFault, vibFault, millis() };   // [F2][F3] same order as in the struct

    // ... then hold the mutex only for the quick copy.
    xSemaphoreTake(statusMutex, portMAX_DELAY);
    status = s;
    xSemaphoreGive(statusMutex);
  }
}

// ---------- Report task: reads the latest status once per second ----------
void reportTask(void *pv) {
  int      cycles    = 0;
  uint32_t lastCount = 0;   // [S1] isrCount at the previous print
  uint32_t lastReads = 0;   // [S2] vibReads at the previous print

  for (;;) {
    SystemStatus s;

    xSemaphoreTake(statusMutex, portMAX_DELAY);
    s = status;                       // copy under the lock
    xSemaphoreGive(statusMutex);      // release BEFORE the slow Serial print

    bool warm = millis() > MQ5_WARMUP_MS;
    Serial.printf("T=%.2fC  vibRMS=%.4fg  gas=%d%s  | %s%s%s%s%s%s\n",      // [F2][F3] six %s after the |
                  s.temp, s.vib, s.gas, warm ? "" : " (warming)",
                  s.tempAlarm ? "[TEMP] " : "", s.gasAlarm ? "[GAS] " : "",
                  s.vibAlarm ? "[VIB] " : "",                 // [F1] comma now, not );
                  s.tempFault ? "[TEMP SENSOR FAULT] " : "",  // [F3]
                  s.gasFault ? "[GAS SENSOR FAULT] " : "",    // [F2]
                  s.vibFault ? "[VIB SENSOR FAULT]" : "");    // [F1]

    // ONE snapshot of each counter; 5 blanks (%) -> 5 values, same order.
    uint32_t now      = isrCount;
    uint32_t nowReads = vibReads;
    Serial.printf("ISR rate: %lu /s   reads: %lu /s   missed: %lu   rms: %.4f g   clients: %d\n",
                  (unsigned long)(now - lastCount),          // -> 1st %lu
                  (unsigned long)(nowReads - lastReads),     // -> 2nd %lu
                  (unsigned long)vibMissed,                  // -> 3rd %lu
                  (float)vibRms,                             // -> %.4f   (note the comma now!)
                  (int)WiFi.softAPgetStationNum());          // -> %d     [W1] phones connected
    Serial.printf("i2c errors: %lu\n", (unsigned long)vibErrors);   // [F1] %lu, not &lu
    lastCount = now;
    lastReads = nowReads;

    // Every 10 s, show how much stack each task still has free (bytes on ESP32).
    if (++cycles % 10 == 0) {
      Serial.printf("stack free: temp=%u vib=%u gas=%u alert=%u report=%u web=%u\n",   // [W2 fix] 6 %u -> 6 values
                    (unsigned)uxTaskGetStackHighWaterMark(hTemp),
                    hVib ? (unsigned)uxTaskGetStackHighWaterMark(hVib) : 0u,
                    (unsigned)uxTaskGetStackHighWaterMark(hGas),
                    (unsigned)uxTaskGetStackHighWaterMark(hAlert),
                    (unsigned)uxTaskGetStackHighWaterMark(NULL),
                    hWeb ? (unsigned)uxTaskGetStackHighWaterMark(hWeb) : 0u);   // [W2]
    }

    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// ---------- Web: the dashboard ----------
// [D1] "/" -> send the whole dashboard page. Happens ONCE per phone, when the page opens.
//      send_P sends PAGE_HTML straight from flash. Plain send() would first COPY all
//      ~11 KB of it into RAM (a String on the heap) every time the page is opened.
void handleRoot() {
  server.send_P(200, "text/html", PAGE_HTML);
}

// [D1] Turn a bool into the JSON words true / false.
const char *tf(bool b) {
  return b ? "true" : "false";
}

// [D1] "/data" -> send ONLY the numbers, as JSON. The page asks for this every second.
void handleData() {
  SystemStatus s;
  xSemaphoreTake(statusMutex, portMAX_DELAY);   // copy under the lock ...
  s = status;
  xSemaphoreGive(statusMutex);                  // ... release BEFORE the slow work

  uint32_t now       = millis();
  bool     warm      = now > MQ5_WARMUP_MS;
  unsigned long warmLeft = warm ? 0 : (MQ5_WARMUP_MS - now + 999) / 1000;   // seconds, rounded up
  bool     tempValid = !isnan(s.temp) && !s.tempFault;   // [F3] alertTask already decided
  // JSON can't contain "nan", so a missing temperature is sent as 0 + tempValid:false.

  // 19 blanks (%) -> 19 values, same order. R"( ... )" = raw string: the " inside need no \.
  snprintf(jsonBuf, sizeof(jsonBuf),
           R"({"temp":%.2f,"tempValid":%s,"tempAlarm":%s,"tempLimit":%.1f,)"
           R"("gas":%d,"gasOk":%s,"gasAlarm":%s,"gasLimit":%d,"warm":%s,"warmLeft":%lu,)"
           R"("vib":%.4f,"vibOk":%s,"vibAlarm":%s,"vibLimit":%.3f,)"
           R"("alarm":%s,"uptime":%lu,"reset":"%s","missed":%lu,"clients":%d})",
           tempValid ? s.temp : 0.0f, tf(tempValid), tf(s.tempAlarm), TEMP_LIMIT_C,        // line 1: 4
           s.gas, tf(!s.gasFault), tf(s.gasAlarm), GAS_LIMIT_ADC, tf(warm), warmLeft,       // [F2] line 2: 6
           s.vib, tf(!s.vibFault), tf(s.vibAlarm), VIBRATION_LIMIT_G_RMS,   // [F1] line 3: 4
           tf(s.alarm), (unsigned long)(now / 1000), bootReason,                            // line 4: 5
           (unsigned long)vibMissed, (int)WiFi.softAPgetStationNum());

  server.send(200, "application/json", jsonBuf);   // "application/json" = "this is data, not a page"
}

// [W2] Waits for phones and answers them.
void webTask(void *pv) {
  server.on("/", handleRoot);     // [W2] "when someone asks for /, run handleRoot" (no ())
  server.on("/data", handleData); // [D1] "when the page asks for /data, run handleData"
  server.begin();                 // [W2] start listening on port 80

  for (;;) {
    server.handleClient();        // [W2] is a phone asking? if yes, answer it now
    vTaskDelay(pdMS_TO_TICKS(5)); // [W2] give other tasks a turn
  }
}

// [W4] Turn the chip's reset code into words a human can read.
const char *resetReasonText() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "power on";
    case ESP_RST_BROWNOUT: return "BROWNOUT (power too weak)";
    case ESP_RST_PANIC:    return "CRASH (panic)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:       return "WATCHDOG reset";
    case ESP_RST_SW:        return "software restart";
    case ESP_RST_EXT:       return "external reset";
    default:                return "other";
  }
}

void setup() {
  Serial.begin(115200);
  bootReason = resetReasonText();                         // [W4] ask ONCE, at boot
  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_LED, OUTPUT);
  analogReadResolution(12);

  Wire.begin();
  Wire.setClock(400000);              // [S2] I2C fast mode: 4x faster reads
  tempSensor.begin();

  Serial.println("\n== Safety Monitor v6 step 2b (sensor faults: vib, gas, temp) ==");     // [F2][F3]
  Serial.printf("Arduino core %d.%d.%d\n", ESP_ARDUINO_VERSION_MAJOR,
                ESP_ARDUINO_VERSION_MINOR, ESP_ARDUINO_VERSION_PATCH);
  Serial.printf("DS18B20 devices found: %d\n", tempSensor.getDeviceCount());
  Serial.printf("Last reset: %s\n", bootReason);          // [W4]
  adxlOk = adxlBegin();
  if (adxlOk) {
    float sum = 0;
    for (int i = 0; i < 100; i++) { sum += adxlMagnitudeG(); delay(5); }
    adxlBaseline = sum / 100;
    Serial.printf("ADXL345 OK, baseline = %.3f g (keep board still at boot)\n", adxlBaseline);
  } else {
    Serial.println("ADXL345 not connected - vibration check disabled");
  }

  // [W1] Start Wi-Fi BEFORE the tasks: if it fails we see it at boot, and Wi-Fi
  //      grabs its memory before our tasks and queue do.
  //      NO while-loop here: softAP() answers true/false immediately.
  //      (A "wait until WL_CONNECTED" loop is for STATION mode and never ends in AP mode.)
  WiFi.mode(WIFI_AP);                                   // [W1] be a router, not a client
  bool apOk = WiFi.softAP(AP_SSID, AP_PASS);            // [W1] true = network is up
  Serial.printf("WiFi AP \"%s\" %s  IP: %s\n",          // [W1] 3 blanks (%s) -> 3 values
                AP_SSID,
                apOk ? "started" : "FAILED",
                WiFi.softAPIP().toString().c_str());

  readingQueue = xQueueCreate(16, sizeof(Reading));
  statusMutex  = xSemaphoreCreateMutex();

  if (readingQueue == NULL || statusMutex == NULL) {
    Serial.println("Out of memory creating queue or mutex - halting");
    while (true) delay(1000);
  }

  xTaskCreate(tempTask,   "temp",   4096, NULL, 1, &hTemp);
  if (adxlOk) xTaskCreatePinnedToCore(vibTask, "vib", 4096, NULL, 3, &hVib, 1);   // [W1 fix] core 1, away from Wi-Fi
  xTaskCreate(gasTask,    "gas",    4096, NULL, 1, &hGas);
  xTaskCreate(alertTask,  "alert",  4096, NULL, 2, &hAlert);
  xTaskCreate(reportTask, "report", 4096, NULL, 1, &hReport);
  xTaskCreatePinnedToCore(webTask, "web", 8192, NULL, 1, &hWeb, 0);   // [W4] 8 KB stack (6 KB left only 320 B), core 0 with Wi-Fi

  // [S1] Start the timer LAST: the ISR uses hVib, so vibTask must already exist.
  // [S2] And only if the ADXL345 works - otherwise hVib is NULL and the ISR would crash.
  if (adxlOk && hVib != NULL) {
    vibTimer = timerBegin(1000000);                  // 1 MHz -> 1 tick = 1 us
    if (vibTimer == NULL) {
      Serial.println("Timer start failed - vibration sampling disabled");
    } else {
      timerAttachInterrupt(vibTimer, &onVibTimer);   // run onVibTimer when the alarm fires
      timerAlarm(vibTimer, SAMPLE_PERIOD_US, true, 0); // every 2500 ticks, repeat, forever
    }
  }
}

void loop() {
  vTaskDelay(pdMS_TO_TICKS(1000));
}