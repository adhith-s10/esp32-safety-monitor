// Factory-floor safety monitor - v2 (FreeRTOS)
// One task per sensor + one alert task. Sensors send readings through a queue.
//
//   tempTask  --/
//   vibTask   ---+--> readingQueue --> alertTask --> buzzer, LED, Serial
//   gasTask   --/
//
// Sensors: DS18B20 (temperature), ADXL345 (vibration), MQ-5 (gas)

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

// ---------- Thresholds: copy YOUR tuned values from the v1 prototype ----------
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

QueueHandle_t readingQueue;   // sensor tasks -> alert task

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
  if (Wire.endTransmission() != 0) return false;   // nothing answered
  if (adxlRead(REG_DEVID) != 0xE5) return false;   // wrong chip
  adxlWrite(REG_DATA_FORMAT, 0x08);                // full resolution, +/-2 g
  adxlWrite(REG_POWER_CTL, 0x08);                  // measurement mode
  return true;
}

float adxlMagnitudeG() {
  Wire.beginTransmission(ADXL_ADDR);
  Wire.write(REG_DATAX0);
  Wire.endTransmission(false);
  Wire.requestFrom((uint8_t)ADXL_ADDR, (uint8_t)6);
  uint8_t b[6];
  for (int i = 0; i < 6; i++) b[i] = Wire.read();   // one byte at a time, in a fixed order
  int16_t x = (int16_t)((b[1] << 8) | b[0]);        // high byte shifted up, OR low byte
  int16_t y = (int16_t)((b[3] << 8) | b[2]);
  int16_t z = (int16_t)((b[5] << 8) | b[4]);
  float gx = x * ADXL_LSB_G, gy = y * ADXL_LSB_G, gz = z * ADXL_LSB_G;
  return sqrtf(gx * gx + gy * gy + gz * gz);
}

// Peak deviation from the resting value over ~200 ms
float vibrationG() {
  float peak = 0;
  for (int i = 0; i < 50; i++) {
    float dev = fabsf(adxlMagnitudeG() - adxlBaseline);
    if (dev > peak) peak = dev;
    vTaskDelay(pdMS_TO_TICKS(4));   // yields the CPU to other tasks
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
  xQueueSend(readingQueue, &r, 0);   // 0 = do not wait; drop if the queue is full
}

// ---------- Sensor tasks ----------
void tempTask(void *pv) {
  for (;;) {
    tempSensor.requestTemperatures();               // blocks ~750 ms, only THIS task waits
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

// ---------- Alert task: the only task that touches buzzer, LED and Serial ----------
void alertTask(void *pv) {
  float temp = NAN, vib = 0, gas = 0;
  uint32_t lastPrint = 0;
  Reading r;

  for (;;) {
    // Sleep until a reading arrives (or 200 ms pass). No CPU is used while waiting.
    if (xQueueReceive(readingQueue, &r, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (r.id == SENSOR_TEMP) temp = r.value;
      if (r.id == SENSOR_VIB)  vib  = r.value;
      if (r.id == SENSOR_GAS)  gas  = r.value;
    }

    bool warm      = millis() > MQ5_WARMUP_MS;
    bool tempValid = !isnan(temp) && temp > -126.0f;       // -127 = sensor missing
    bool tempAlarm = tempValid && temp > TEMP_LIMIT_C;
    bool gasAlarm  = warm && gas > GAS_LIMIT_ADC;
    bool vibAlarm  = adxlOk && vib > VIBRATION_LIMIT_G;
    bool alarm     = tempAlarm || gasAlarm || vibAlarm;

    digitalWrite(PIN_LED, alarm);
    digitalWrite(PIN_BUZZER, alarm);

    if (millis() - lastPrint >= 1000) {
      lastPrint = millis();
      Serial.printf("T=%.2fC  vib=%.3fg  gas=%d%s  | %s%s%s\n",
                    temp, vib, (int)gas, warm ? "" : " (warming)",
                    tempAlarm ? "[TEMP] " : "", gasAlarm ? "[GAS] " : "",
                    vibAlarm ? "[VIB]" : "");
    }
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_LED, OUTPUT);
  analogReadResolution(12);

  Wire.begin();
  tempSensor.begin();

  Serial.println("\n== Safety Monitor v2 (FreeRTOS) ==");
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

  // Queue holding up to 16 readings
  readingQueue = xQueueCreate(16, sizeof(Reading));

  // xTaskCreate(function, name, stack bytes, parameter, priority, handle)
  xTaskCreate(tempTask,  "temp",  4096, NULL, 1, NULL);
  if (adxlOk) xTaskCreate(vibTask, "vib", 4096, NULL, 1, NULL);
  xTaskCreate(gasTask,   "gas",   4096, NULL, 1, NULL);
  xTaskCreate(alertTask, "alert", 4096, NULL, 2, NULL);   // higher priority: reacts first
}

void loop() {
  // Everything now runs in tasks, so the Arduino loop has nothing to do.
  vTaskDelay(pdMS_TO_TICKS(1000));
}