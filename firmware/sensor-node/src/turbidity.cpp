#include <Arduino.h>
#define TURBIDITY_PIN 35
#define WINDOW_SIZE 5

float turbidity_values[WINDOW_SIZE];
void setup()
{
    pinMode(35, INPUT);
    Serial.begin(115200);
}

void loop()
{
    for (int i = 0; i < WINDOW_SIZE-1; i++)
    {
        turbidity_values[i] = turbidity_values[i + 1];
    }
    // Module OUT --[10k]--+-- GPIO35 --[20k]-- GND: pin sees 2/3, so x1.5 = module volts
    turbidity_values[WINDOW_SIZE - 1] = analogReadMilliVolts(TURBIDITY_PIN) / 1000.0 * 1.5;

    float turbidity = 0;
    for (int i = 0; i < WINDOW_SIZE; i++)
    {
        turbidity += turbidity_values[i];
    }

    float turbidity_avg = turbidity / WINDOW_SIZE;

    float voltage = turbidity_avg;   // already module volts

    float ntu = 0.0;
    if (voltage < 2.5) {
        ntu = 3000.0;
    }
    else if (voltage >= 4.2)
    {
        ntu = 0;
    }
    else {
        ntu = -1120.4 * (voltage * voltage) + 5742.3 * voltage - 4352.9;
    }
    
    Serial.print("Avg V: ");
    Serial.println(turbidity_avg);
    Serial.print("Voltage: ");
    Serial.println(voltage);
    Serial.print("NTU: ");
    Serial.println(ntu);

    delay(1000);
}
// 5v