#ifndef PINS_H
#define PINS_H

// SSR-40DA control inputs: ESP32 GPIO -> SSR pin 3 (+), GND -> SSR pin 4 (-).
#define PIN_STATUS_LED 2

// SSR channels. These pins drive only the low-voltage SSR inputs.
// GPIO25 and GPIO27 sit beside GPIO26 on the DevKit header.
#define PIN_OUTPUT_1 4
#define PIN_OUTPUT_2 26
#define PIN_OUTPUT_3 25
#define PIN_OUTPUT_4 27
// Three installed SSR channels. GPIO27 stays reserved for a future fourth channel.
#define RAS_OUTPUT_PINS PIN_OUTPUT_1, PIN_OUTPUT_2, PIN_OUTPUT_3

// Float/reed inputs. Keep the original float wiring.
#define PIN_FLOAT_1 13
#define PIN_FLOAT_2 14
#define PIN_FLOAT_3 16
#define PIN_FLOAT_4 17

// AC301 TTL UART2, wired directly to ESP32 RX/TX. GPIO26 is already SSR 2.
#define PIN_AC301_RX 33
#define PIN_AC301_TX 32

#endif
