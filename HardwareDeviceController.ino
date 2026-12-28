#include <Arduino.h>

#include "config/Settings.h"
#include "drivers/DeviceController.h"
#include "drivers/FloatController.h"
#include "drivers/PowerMeter.h"
#include "modules/CommandRouter.h"
#include "modules/EdgeV2.h"
#include "services/EdgeNetwork.h"

EdgeNetwork edgeNetwork;

namespace
{
String commandBuffer;
bool commandOverflow = false;
unsigned long lastFloatLogAt = 0;

void readSerialCommands()
{
    while (Serial.available() > 0)
    {
        const char value = static_cast<char>(Serial.read());
        if (value == '\r' || value == '\n')
        {
            if (commandOverflow)
            {
                Serial.println("ERR command too long");
            }
            else if (commandBuffer.length() > 0)
            {
                if (!commandBuffer.startsWith("wifi-hotspot "))
                    commandBuffer.trim();
                if (!edgeNetwork.handleUsbCommand(commandBuffer)
                    && !edgev2fw::serial(commandBuffer))
                    handleSerialCommand(commandBuffer);
            }
            commandBuffer.clear();
            commandOverflow = false;
            continue;
        }

        if (commandBuffer.length() < COMMAND_BUFFER_SIZE - 1)
        {
            commandBuffer += value;
        }
        else
        {
            commandOverflow = true;
        }
    }
}
}

void setup()
{
    Serial.begin(SERIAL_BAUD_RATE);
    delay(500);

    setupDeviceController();
    setupFloatController();
    setupPowerMeter();
    edgeNetwork.begin();
    Serial.println("READY");
    printCommandHelp();
    printFloatStatus();
    handleSerialCommand("quiet");
    allOutputsOff();
}

void loop()
{
    edgeNetwork.loop();
    pollFloatInputs();
    pollPowerMeter();
    readSerialCommands();

    const unsigned long now = millis();
    if (isFloatLogEnabled() && now - lastFloatLogAt >= FLOAT_LOG_INTERVAL_MS)
    {
        lastFloatLogAt = now;
        Serial.println("----");
        printFloatStatus();
    }
}
