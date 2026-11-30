// Factory-floor safety monitor - v3 (FreeRTOS + mutex)
//
//   tempTask  --\
//   vibTask   ---+--> readingQueue --> alertTask --> buzzer, LED
//   gasTask   --/                          |
//                                          v  (writes, under mutex)
//                                   shared "status"
//                                          |  (reads, under mutex)
//                                          v
//                                     reportTask --> Serial
//
// reportTask stands in for the Wi-Fi/MQTT task we will add later:
// any task that only needs the LATEST state reads the shared status.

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
#define REG_POWER_CTL    0x2D
#define REG_DATA_FORMAT  0x31
#define REG_DATAX0       0x32
#define ADXL_LSB_G       0.0039f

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
  adxlWrite(REG_POWER_CTL, 0x08);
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

float vibrationG() {
  float peak = 0;
  for (int i = 0; i < 50; i++) {
    float dev = fabsf(adxlMagnitudeG() - adxlBaseline);
    if (dev > peak) peak = dev;
    vTaskDelay(pdMS_TO_TICKS(4));
  }
  return peak;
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
    sendReading(SENSOR_TEMP, tempSensor.getTempCByIndex(0));
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

void vibTask(void *pv) {
  for (;;) {
    sendReading(SENSOR_VIB, vibrationG());
    vTaskDelay(pdMS_TO_TICKS(100));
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
  int cycles = 0;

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
  tempSensor.begin();

  Serial.println("\n== Safety Monitor v3 (FreeRTOS + mutex) ==");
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
  if (adxlOk) xTaskCreate(vibTask, "vib", 4096, NULL, 1, &hVib);
  xTaskCreate(gasTask,    "gas",    4096, NULL, 1, &hGas);
  xTaskCreate(alertTask,  "alert",  4096, NULL, 2, &hAlert);
  xTaskCreate(reportTask, "report", 4096, NULL, 1, &hReport);
}

void loop() {
  vTaskDelay(pdMS_TO_TICKS(1000));
}