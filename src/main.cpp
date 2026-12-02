// Factory-floor safety monitor - v4 step 2 (timer-driven vibration sampling)
//
//   hardware timer (400 Hz) --> ISR --taps--> vibTask
//
//   tempTask  --+
//   vibTask   --+--> readingQueue --> alertTask --> buzzer, LED
//   gasTask   --+                         |
//                                         v  (writes, under mutex)
//                                  shared "status"
//                                         |  (reads, under mutex)
//                                         v
//                                    reportTask --> Serial
//
// reportTask stands in for the Wi-Fi/MQTT task we will add later:
// any task that only needs the LATEST state reads the shared status.
//
// Lines marked  // [S1]  were added in v4 step 1.
// Lines marked  // [S2]  were added in v4 step 2.

#include <Arduino.h>
#include <Wire.h>
#include <OneWire.h>
#include <DallasTemperature.h>

// ---------- Pins ----------
#define PIN_DS18B20   4
#define PIN_MQ5_AO    34
#define PIN_BUZZER    25
#define PIN_LED       2
// I2C: SDA = 21, SCL = 22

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
#define SEND_EVERY_N      100   // [S2] send one vibration value per 100 reads (4 per second)

// ---------- Thresholds: copy YOUR tuned values ----------
const float    TEMP_LIMIT_C      = 40.0f;
const int      GAS_LIMIT_ADC     = 1600;
const float    VIBRATION_LIMIT_G = 0.3f;
const uint32_t MQ5_WARMUP_MS     = 30000;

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
  uint32_t updatedMs;
};

QueueHandle_t     readingQueue;   // sensor tasks -> alert task
SemaphoreHandle_t statusMutex;    // protects `status`
SystemStatus      status = { NAN, 0, 0, false, false, false, false, 0 };

TaskHandle_t hTemp = NULL, hVib = NULL, hGas = NULL, hAlert = NULL, hReport = NULL;

OneWire oneWire(PIN_DS18B20);
DallasTemperature tempSensor(&oneWire);

bool  adxlOk = false;
float adxlBaseline = 1.0f;

// ---------- Timer + counters ----------
// Single-writer rule: each counter is written by ONE place only, read by others.
hw_timer_t       *vibTimer  = NULL;   // [S1] handle to the hardware timer
volatile uint32_t isrCount  = 0;      // [S1] beats      - written only by the ISR
volatile uint32_t vibReads  = 0;      // [S2] reads done - written only by vibTask
volatile uint32_t vibMissed = 0;      // [S2] beats missed - written only by vibTask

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

// [S2] vibrationG() was REMOVED: it did its own 50 reads with vTaskDelay(4),
//      which is exactly the uneven timing the hardware timer now replaces.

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
    sendReading(SENSOR_TEMP, tempSensor.getTempCByIndex(0));
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// [S2] vibTask is now woken by the timer: one read per beat, 400 reads per second.
void vibTask(void *pv) {
  uint32_t n    = 0;     // reads since start - declared BEFORE the loop so it keeps counting
  float    peak = 0;     // biggest deviation from baseline in the current group of 100

  for (;;) {
    // 1. Sleep until the ISR taps us. Returns how many taps were waiting (normally 1).
    uint32_t taps = ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    // 2. More than 1 tap means beats went by while we were busy.
    vibMissed = vibMissed + (taps - 1);

    // 3. ONE read per beat (about 0.2 ms at 400 kHz I2C).
    float dev = fabsf(adxlMagnitudeG() - adxlBaseline);
    if (dev > peak) peak = dev;

    // 4. Count it.
    vibReads = vibReads + 1;

    // 5. Every 100th read: send the peak of those 100 reads, then start a new group.
    n = n + 1;
    if (n % SEND_EVERY_N == 0) {
      sendReading(SENSOR_VIB, peak);
      peak = 0;
    }
    // No vTaskDelay here: the timer decides when we run.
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

  for (;;) {
    if (xQueueReceive(readingQueue, &r, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (r.id == SENSOR_TEMP) temp = r.value;
      if (r.id == SENSOR_VIB)  vib  = r.value;
      if (r.id == SENSOR_GAS)  gas  = r.value;
    }

    bool warm      = millis() > MQ5_WARMUP_MS;
    bool tempValid = !isnan(temp) && temp > -126.0f;
    bool tempAlarm = tempValid && temp > TEMP_LIMIT_C;
    bool gasAlarm  = warm && gas > GAS_LIMIT_ADC;
    bool vibAlarm  = adxlOk && vib > VIBRATION_LIMIT_G;
    bool alarm     = tempAlarm || gasAlarm || vibAlarm;

    digitalWrite(PIN_LED, alarm);
    digitalWrite(PIN_BUZZER, alarm);

    // Build the whole snapshot first, OUTSIDE the lock ...
    SystemStatus s = { temp, vib, (int)gas, tempAlarm, gasAlarm, vibAlarm, alarm, millis() };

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
    Serial.printf("T=%.2fC  vib=%.3fg  gas=%d%s  | %s%s%s\n",
                  s.temp, s.vib, s.gas, warm ? "" : " (warming)",
                  s.tempAlarm ? "[TEMP] " : "", s.gasAlarm ? "[GAS] " : "",
                  s.vibAlarm ? "[VIB]" : "");

    // [S1]+[S2] Take ONE snapshot of each counter, print the change since last second.
    uint32_t now      = isrCount;
    uint32_t nowReads = vibReads;
    Serial.printf("ISR rate: %lu /s   reads: %lu /s   missed: %lu\n",
                  (unsigned long)(now - lastCount),
                  (unsigned long)(nowReads - lastReads),
                  (unsigned long)vibMissed);
    lastCount = now;
    lastReads = nowReads;

    // Every 10 s, show how much stack each task still has free (bytes on ESP32).
    if (++cycles % 10 == 0) {
      Serial.printf("stack free: temp=%u vib=%u gas=%u alert=%u report=%u\n",
                    (unsigned)uxTaskGetStackHighWaterMark(hTemp),
                    hVib ? (unsigned)uxTaskGetStackHighWaterMark(hVib) : 0u,
                    (unsigned)uxTaskGetStackHighWaterMark(hGas),
                    (unsigned)uxTaskGetStackHighWaterMark(hAlert),
                    (unsigned)uxTaskGetStackHighWaterMark(NULL));
    }

    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_LED, OUTPUT);
  analogReadResolution(12);

  Wire.begin();
  Wire.setClock(400000);              // [S2] I2C fast mode: 4x faster reads
  tempSensor.begin();

  Serial.println("\n== Safety Monitor v4 step 2 (timer-driven vibration) ==");
  Serial.printf("Arduino core %d.%d.%d\n", ESP_ARDUINO_VERSION_MAJOR,
                ESP_ARDUINO_VERSION_MINOR, ESP_ARDUINO_VERSION_PATCH);
  Serial.printf("DS18B20 devices found: %d\n", tempSensor.getDeviceCount());

  adxlOk = adxlBegin();
  if (adxlOk) {
    float sum = 0;
    for (int i = 0; i < 100; i++) { sum += adxlMagnitudeG(); delay(5); }
    adxlBaseline = sum / 100;
    Serial.printf("ADXL345 OK, baseline = %.3f g (keep board still at boot)\n", adxlBaseline);
  } else {
    Serial.println("ADXL345 not connected - vibration check disabled");
  }

  readingQueue = xQueueCreate(16, sizeof(Reading));
  statusMutex  = xSemaphoreCreateMutex();

  if (readingQueue == NULL || statusMutex == NULL) {
    Serial.println("Out of memory creating queue or mutex - halting");
    while (true) delay(1000);
  }

  xTaskCreate(tempTask,   "temp",   4096, NULL, 1, &hTemp);
  if (adxlOk) xTaskCreate(vibTask, "vib", 4096, NULL, 3, &hVib);   // [S2] priority 1 -> 3
  xTaskCreate(gasTask,    "gas",    4096, NULL, 1, &hGas);
  xTaskCreate(alertTask,  "alert",  4096, NULL, 2, &hAlert);
  xTaskCreate(reportTask, "report", 4096, NULL, 1, &hReport);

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