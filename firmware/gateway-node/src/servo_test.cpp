#include <Arduino.h>
#include <ESP32Servo.h>

// SG90 แบบ 360 องศา: หมุนไป 1 ครั้ง แล้วหมุนกลับ 1 ครั้ง
// ปรับเลขข้างล่างจนพอดี แล้วเอาเลขไปใส่ในส่วน Feeder ของ src/main.cpp
//   FEED_SPEED -> FEEDER_SPEED      FEED_TIME -> FEEDER_TIME_MS
//   BACK_SPEED -> FEEDER_BACK_SPEED BACK_TIME -> FEEDER_BACK_MS

Servo myServo;

#define SERVO_PIN  26
#define FEED_SPEED 110   // หมุนไป:   90 = หยุด, ยิ่งห่าง 90 ยิ่งเร็ว
#define FEED_TIME  400   // หมุนไปนานกี่ ms
#define BACK_SPEED 80    // หมุนกลับ: ต่ำกว่า 90 = อีกทาง (110 <-> 70 เร็วเท่ากัน)
#define BACK_TIME  400   // หมุนกลับนานกี่ ms (ถ้ากลับไม่ถึงที่เดิม ให้เพิ่ม)

void spin(int speed, int time) {
  myServo.attach(SERVO_PIN);
  myServo.write(speed);   // หมุน
  delay(time);            // นานแค่ไหน
  myServo.detach();       // ตัดสัญญาณ = หยุด
}

void setup() {
  Serial.begin(115200);
}

void loop() {
  Serial.println("ไป");
  spin(FEED_SPEED, FEED_TIME);
  delay(300);             // พักนิดนึง
  Serial.println("กลับ");
  spin(BACK_SPEED, BACK_TIME);
  

  delay(3000);            // พัก 3 วินาที แล้วทำใหม่
}
