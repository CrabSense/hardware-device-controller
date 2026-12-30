#ifndef SETTINGS_H
#define SETTINGS_H

#define SERIAL_BAUD_RATE 115200
#define COMMAND_BUFFER_SIZE 192
#define FLOAT_DEBOUNCE_MS 50
#define FLOAT_LOG_INTERVAL_MS 2000

// SSR-40DA input is active-high: HIGH enables the SSR, LOW disables it.
#define OUTPUT_ACTIVE_LEVEL HIGH
#define OUTPUT_INACTIVE_LEVEL LOW

// Reed switch closed to GND is treated as an active float signal.
#define FLOAT_ACTIVE_LEVEL LOW
#define WIFI_CONNECT_TIMEOUT_MS 15000
#define TELEMETRY_INTERVAL_MS 1000
#define PROVISION_HTTP_PORT 80
#define DEFAULT_KIOSK_URL "http://192.168.1.10:8090"

#define AC301_BAUD_RATE 9600
#define AC301_POLL_INTERVAL_MS 2000
#define AC301_SLAVE_ADDR 2

// Định danh firmware/board báo lên BE. Không hardcode trong code logic.
#define FIRMWARE_VERSION "2.0.0-rc2"
#define HARDWARE_MODEL "ESP32-V1"
// Tiền tố device code; hậu tố lấy 4 ký tự cuối MAC nên mỗi board là duy nhất.
#define DEVICE_CODE_PREFIX "CrabSense-"

#endif
