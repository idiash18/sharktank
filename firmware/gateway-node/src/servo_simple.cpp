#include <Arduino.h>
#include <ESP32Servo.h>

// เซอร์โว 360 องศา: write() ไม่ใช่มุม แต่เป็นความเร็ว
//   write(90)  = หยุด
//   write(110) = หมุนช้าๆ ทางหนึ่ง   (ยิ่งห่าง 90 ยิ่งเร็ว, 180 = เร็วสุด)
//   write(70)  = หมุนช้าๆ อีกทาง     (0 = เร็วสุด)

Servo feeder_servo;
int servo_pin = 26;

int speed     = 110;   // ความเร็ว (90 = หยุด)
int turn_time = 400;   // หมุนนานกี่ ms  <- ปรับตัวนี้จนหมุนได้ 90 องศาพอดี

void setup() {
  feeder_servo.attach(servo_pin);

  feeder_servo.write(speed);   // เริ่มหมุน
  delay(turn_time);            // รอ
  feeder_servo.write(90);      // หยุด
  delay(100);
  feeder_servo.detach();       // ปล่อยสัญญาณ ให้หยุดนิ่งสนิท
}

void loop() {
}
