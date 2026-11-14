// Factory-floor safety monitor - prototype v1 (ESP32)
// Sensors: DS18B20 (temperature), ADXL345 (vibration), MQ-5 (gas)

#include <Arduino.h>
#include <Wire.h>
#include <OneWire.h>
#include <DallasTemperature.h>

// ---------- Pins ----------
#define PIN_DS18B20   4    // 1-wire data (4.7k pull-up to 3.3V)
#define PIN_MQ5_AO    34   // ADC1 channel, input only (through voltage divider!)
#define PIN_BUZZER    25
#define PIN_LED       2    // on-board LED
// I2C uses default ESP32 pins: SDA = 21, SCL = 22

// ---------- ADXL345 registers ----------
#define ADXL_ADDR        0x53   // ALT ADDRESS pin low / unconnected
#define REG_DEVID        0x00   // should read 0xE5
#define REG_POWER_CTL    0x2D
#define REG_DATA_FORMAT  0x31
#define REG_DATAX0       0x32   // 6 bytes: X0 X1 Y0 Y1 Z0 Z1
#define ADXL_LSB_G       0.0039f  // 3.9 mg/LSB in full-resolution mode

// ---------- Thresholds (tune these on your bench) ----------
const float TEMP_LIMIT_C        = 32.0f;  // raise for real use
const int   GAS_LIMIT_ADC       = 1000;   // 0-4095; calibrate in clean air first
const float VIBRATION_LIMIT_G   = 0.05f;   // deviation of |a| from 1 g
const uint32_t MQ5_WARMUP_MS    = 30000;  // MQ-5 heater needs time; 24 h for best accuracy

bool adxlOk = false;  // set in setup(); vibration is skipped if sensor is absent
float adxlBaseline = 1.0f;  // resting |a| measured at startup
OneWire oneWire(PIN_DS18B20);
DallasTemperature tempSensor(&oneWire);

// ---------- ADXL345 helpers (raw register access) ----------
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
  // Probe first: if nothing answers at 0x53, don't touch the sensor at all
  Wire.beginTransmission(ADXL_ADDR);
  if (Wire.endTransmission() != 0) return false;
  if (adxlRead(REG_DEVID) != 0xE5) return false;
  adxlWrite(REG_DATA_FORMAT, 0x08);  // full resolution, +/-2 g
  adxlWrite(REG_POWER_CTL, 0x08);    // measurement mode
  return true;
}

// Returns |a| in g. Sitting still it should read ~1.00.
float adxlMagnitudeG() {
  Wire.beginTransmission(ADXL_ADDR);
  Wire.write(REG_DATAX0);
  Wire.endTransmission(false);
  Wire.requestFrom((uint8_t)ADXL_ADDR, (uint8_t)6);
  int16_t x = Wire.read() | (Wire.read() << 8);
  int16_t y = Wire.read() | (Wire.read() << 8);
  int16_t z = Wire.read() | (Wire.read() << 8);
  float gx = x * ADXL_LSB_G, gy = y * ADXL_LSB_G, gz = z * ADXL_LSB_G;
  return sqrtf(gx * gx + gy * gy + gz * gz);
}

// Peak deviation from 1 g over a short window = simple vibration measure
float vibrationG() {
  float peak = 0;
  for (int i = 0; i < 50; i++) {
    float dev = fabsf(adxlMagnitudeG() - adxlBaseline);
    if (dev > peak) peak = dev;
    delay(4);
  }
  return peak;
}

// Average several ADC samples to reduce noise
int readGas() {
  long sum = 0;
  for (int i = 0; i < 16; i++) { sum += analogRead(PIN_MQ5_AO); delay(2); }
  return sum / 16;
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_LED, OUTPUT);
  analogReadResolution(12);

  Wire.begin();  // SDA 21, SCL 22
  tempSensor.begin();

  Serial.println("\n== Safety Monitor prototype ==");
  Serial.printf("DS18B20 devices found: %d\n", tempSensor.getDeviceCount());
  adxlOk = adxlBegin();
  if (adxlOk) {
  float sum = 0;
  for (int i = 0; i < 100; i++) { sum += adxlMagnitudeG(); delay(5); }
  adxlBaseline = sum / 100;
  Serial.printf("ADXL345 baseline = %.3f g (keep board still at boot)\n", adxlBaseline);
}
  Serial.println(adxlOk ? "ADXL345 OK" : "ADXL345 not connected - vibration check disabled");
  Serial.println("MQ-5 warming up...");
}

void loop() {
  tempSensor.requestTemperatures();
  float tempC = tempSensor.getTempCByIndex(0);   // -127 means sensor not read
  float vib   = adxlOk ? vibrationG() : 0.0f;
  int   gas   = readGas();
  bool  warm  = millis() > MQ5_WARMUP_MS;

  bool tempAlarm = (tempC != DEVICE_DISCONNECTED_C) && (tempC > TEMP_LIMIT_C);
  bool gasAlarm  = warm && (gas > GAS_LIMIT_ADC);
  bool vibAlarm  = adxlOk && (vib > VIBRATION_LIMIT_G);
  bool alarm     = tempAlarm || gasAlarm || vibAlarm;

  digitalWrite(PIN_LED, alarm);
  digitalWrite(PIN_BUZZER, alarm);

  Serial.printf("T=%.2fC  vib=%.3fg  gas=%d%s  | %s%s%s\n",
                tempC, vib, gas, warm ? "" : " (warming)",
                tempAlarm ? "[TEMP] " : "", gasAlarm ? "[GAS] " : "",
                vibAlarm ? "[VIB]" : "");

  delay(500);
}