void setup() {#include <Arduino.h>
#include <Wire.h>
#include <string.h>
#include <stdlib.h>
#include "driver/gpio.h"

// ---------- ขา (ตามแผนผัง) ----------
#define TRIG_PIN 5
#define ECHO_PIN 34 // ผ่านตัวแบ่งแรงดัน 1kΩ/2kΩ
#define SDA_PIN 21
#define SCL_PIN 22
#define LED_GREEN 18
#define LED_YELLOW 19
#define LED_RED 23
#define BUZZER_PIN 25
#define RELAY_PIN 26 // ปั๊มสูบน้ำออก

#define RELAY_ON LOW // ถ้ารีเลย์เป็น Active HIGH ให้สลับ HIGH/LOW
#define RELAY_OFF HIGH

// ---------- ค่าตั้ง (ระยะจากเซนเซอร์ถึงผิวน้ำ, ซม.) ----------
const int PUMP_ON_CM = 100; // น้ำสูงถึงนี้ -> เปิดปั๊ม + เตือน
const int PUMP_OFF_CM = 130; // น้ำลดถึงนี้ -> ปิดปั๊ม
const int LOW_CM = 170; // น้ำต่ำกว่านี้ -> ไฟเหลือง
const int SLEEP_SECONDS = 10; // ตื่นมาวัดทุกกี่วินาที
const int LOG_EVERY_WAKE = 1; // ทดสอบ = 1 / ใช้งานจริงเปลี่ยนเป็น 60
const int LOCKOUT_WAKES = 30; // พักปั๊มหลังผิดปกติ ~7 นาที
const unsigned long RUN_MAX_MS = 10UL * 60UL * 1000UL; // ปั๊มเดินสูงสุด 10 นาที

RTC_DATA_ATTR int wakeCount = 0;
RTC_DATA_ATTR int lockoutWakes = 0;
RTC_DATA_ATTR int errWake = 0;

// ---------- DS3231 (คุยผ่าน Wire ตรง ไม่ใช้ไลบรารี) ----------
#define DS3231_ADDR ((uint8_t)0x68)
bool rtcOK = false;

struct TimeInfo { int y, mo, d, h, mi, s; };

uint8_t bcd2dec(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
uint8_t dec2bcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }

bool rtcRead(TimeInfo &t) {
  Wire.beginTransmission(DS3231_ADDR);
  Wire.write((uint8_t)0x00);
  if (Wire.endTransmission() != 0) return false;
  if (Wire.requestFrom(DS3231_ADDR, (size_t)7) != 7) return false;
  t.s = bcd2dec(Wire.read() & 0x7F);
  t.mi = bcd2dec(Wire.read());
  t.h = bcd2dec(Wire.read() & 0x3F);
  Wire.read(); // วันในสัปดาห์ (ไม่ใช้)
  t.d = bcd2dec(Wire.read());
  t.mo = bcd2dec(Wire.read() & 0x1F);
  t.y = 2000 + bcd2dec(Wire.read());
  return true;
}

void rtcWrite(int y, int mo, int d, int h, int mi, int s) {
  Wire.beginTransmission(DS3231_ADDR);
  Wire.write((uint8_t)0x00);
  Wire.write(dec2bcd(s));
  Wire.write(dec2bcd(mi));
  Wire.write(dec2bcd(h));
  Wire.write((uint8_t)1); // วันในสัปดาห์ (ไม่ใช้)
  Wire.write(dec2bcd(d));
  Wire.write(dec2bcd(mo));
  Wire.write(dec2bcd(y - 2000));
  Wire.endTransmission();

  // ล้างแฟลก OSF (รีจิสเตอร์ 0x0F) = บอกว่าตั้งเวลาแล้ว
  Wire.beginTransmission(DS3231_ADDR);
  Wire.write((uint8_t)0x0F);
  Wire.write((uint8_t)0x00);
  Wire.endTransmission();
}

bool rtcLostPower() {
  Wire.beginTransmission(DS3231_ADDR);
  Wire.write((uint8_t)0x0F);
  if (Wire.endTransmission() != 0) return false;
  if (Wire.requestFrom(DS3231_ADDR, (size_t)1) != 1) return false;
  return (Wire.read() & 0x80) != 0;
}

// ตั้งเวลาจากเวลาตอนคอมไพล์
void setFromCompileTime() {
  const char* months = "JanFebMarAprMayJunJulAugSepOctNovDec";
  char mon[4] = {__DATE__[0], __DATE__[1], __DATE__[2], 0};
  const char* p = strstr(months, mon);
  int mo = p ? (int)((p - months) / 3) + 1 : 1;
  int d = atoi(__DATE__ + 4);
  int y = atoi(__DATE__ + 7);
  int h = atoi(__TIME__);
  int mi = atoi(__TIME__ + 3);
  int s = atoi(__TIME__ + 6);
  rtcWrite(y, mo, d, h, mi, s);
}

// ---------- เซนเซอร์ ----------
long readDistanceCM() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);
  long duration = pulseIn(ECHO_PIN, HIGH, 30000);
  if (duration == 0) return -1;
  return duration * 0.034 / 2;
}

// วัด 5 ครั้ง ใช้ค่ากลาง
long readStable() {
  long v[5];
  for (int i = 0; i < 5; i++) { v[i] = readDistanceCM(); delay(60); }
  for (int i = 0; i < 4; i++)
    for (int j = i + 1; j < 5; j++)
      if (v[j] < v[i]) { long t = v[i]; v[i] = v[j]; v[j] = t; }
  return v[2];
}

// ---------- บันทึกลง Serial (วันที่,เวลา,เหตุการณ์,ระยะ) ----------
void logEvent(const char* event, long dist) {
  TimeInfo t;
  if (rtcOK && rtcRead(t)) {
    Serial.printf("%04d-%02d-%02d,%02d:%02d:%02d,%s,%ld\n",
                  t.y, t.mo, t.d, t.h, t.mi, t.s, event, dist);
  } else {
    Serial.printf("NO-RTC,NO-RTC,%s,%ld\n", event, dist);
  }
}

void beep(int times) {
  for (int i = 0; i < times; i++) {
    digitalWrite(BUZZER_PIN, HIGH); delay(150);
    digitalWrite(BUZZER_PIN, LOW); delay(150);
  }
}

void setLeds(bool g, bool y, bool r) {
  digitalWrite(LED_GREEN, g);
  digitalWrite(LED_YELLOW, y);
  digitalWrite(LED_RED, r);
}

// ---------- สูบจนน้ำลดถึงระดับปลอดภัย ----------
const char* runPump(long &d) {
  unsigned long start = millis();
  int errCount = 0;
  const char* reason = "PUMP_OFF_TIMEOUT";

  digitalWrite(RELAY_PIN, RELAY_ON);
  while (millis() - start < RUN_MAX_MS) {
    beep(3);
    d = readStable();
    if (d < 0) { // เซนเซอร์อ่านไม่ได้ 3 ครั้งติด -> หยุดปั๊ม
      if (++errCount >= 3) { reason = "PUMP_OFF_SENSOR_ERR"; break; }
      continue;
    }
    errCount = 0;
    if (d >= PUMP_OFF_CM) { reason = "PUMP_OFF_OK"; break; }
  }
  digitalWrite(RELAY_PIN, RELAY_OFF);
  digitalWrite(BUZZER_PIN, LOW);
  return reason;
}

// ---------- หลับ ----------
void goSleep() {
  setLeds(LOW, LOW, LOW);
  digitalWrite(BUZZER_PIN, LOW);
  digitalWrite(RELAY_PIN, RELAY_OFF);
  gpio_hold_en((gpio_num_t)RELAY_PIN); // ล็อกสถานะรีเลย์ตอนหลับ
  gpio_deep_sleep_hold_en();
  esp_sleep_enable_timer_wakeup((uint64_t)SLEEP_SECONDS * 1000000ULL);
  esp_deep_sleep_start();
}

// ---------- setup ----------
void setup() {
  Serial.begin(115200);

  gpio_deep_sleep_hold_dis();
  gpio_hold_dis((gpio_num_t)RELAY_PIN);

  pinMode(RELAY_PIN, OUTPUT); digitalWrite(RELAY_PIN, RELAY_OFF);
  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(LED_GREEN, OUTPUT);
  pinMode(LED_YELLOW, OUTPUT);
  pinMode(LED_RED, OUTPUT);

  Wire.begin(SDA_PIN, SCL_PIN);
  TimeInfo tmp;
  rtcOK = rtcRead(tmp);
  if (rtcOK && rtcLostPower()) setFromCompileTime();

  long d = readStable();
  bool locked = lockoutWakes > 0;
  if (locked) lockoutWakes--;

  if (d > 0 && d <= PUMP_ON_CM) {
    // ---- น้ำสูง ----
    setLeds(LOW, LOW, HIGH);
    if (locked) {
      logEvent("PUMP_LOCKED", d);
      beep(5);
    } else {
      logEvent("PUMP_ON", d);
      const char* r = runPump(d);
      logEvent(r, d);
      if (strcmp(r, "PUMP_OFF_OK") != 0) lockoutWakes = LOCKOUT_WAKES;
    }
    wakeCount = 0;
    errWake = 0;

  } else if (d >= LOW_CM) {
    // ---- น้ำต่ำ (ไฟเหลือง) ----
    setLeds(LOW, HIGH, LOW);
    delay(2000);
    if (wakeCount % LOG_EVERY_WAKE == 0) logEvent("LOW_WATER", d);
    wakeCount++;
    errWake = 0;

  } else if (d > 0) {
    // ---- ปกติ (ไฟเขียว) ----
    setLeds(HIGH, LOW, LOW);
    delay(2000);
    if (wakeCount % LOG_EVERY_WAKE == 0) logEvent("NORMAL", d);
    wakeCount++;
    errWake = 0;

  } else {
    // ---- เซนเซอร์อ่านไม่ได้ (เหลือง+แดง) ----
    setLeds(LOW, HIGH, HIGH);
    beep(2);
    if (errWake % LOG_EVERY_WAKE == 0) logEvent("SENSOR_ERROR", d);
    errWake++;
  }

  goSleep();
}

  // put your setup code here, to run once:

}

void loop() {
  // put your main code here, to run repeatedly:

}
