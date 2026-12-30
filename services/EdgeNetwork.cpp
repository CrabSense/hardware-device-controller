#include "EdgeNetwork.h"
#include "../modules/EdgeV2.h"

#include "../config/Settings.h"
#include "../drivers/DeviceController.h"
#include "../drivers/FloatController.h"
#include "../drivers/PowerMeter.h"

#include <ArduinoJson.h>
#include <ctype.h>
#include <DNSServer.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>

namespace
{
Preferences preferences;
DNSServer dnsServer;
WebServer server(PROVISION_HTTP_PORT);
EdgeNetwork *instance = nullptr;
}

void EdgeNetwork::begin()
{
    instance = this;
    preferences.begin("edge", false);
    ssid = preferences.getString("ssid", "");
    password = preferences.getString("password", "");
    kioskUrl = preferences.getString("kioskUrl", DEFAULT_KIOSK_URL);
    profileCode = preferences.getString("profileCode", "");
    controllerSecret = preferences.getString("deviceKey", "");

    server.on("/", HTTP_GET, []() { instance->handleProvisionPage(); });
    server.on("/generate_204", HTTP_GET, []() { instance->handleCaptiveRedirect(); });
    server.on("/hotspot-detect.html", HTTP_GET,
              []() { instance->handleCaptiveRedirect(); });
    server.on("/connecttest.txt", HTTP_GET,
              []() { instance->handleCaptiveRedirect(); });
    server.on("/ncsi.txt", HTTP_GET,
              []() { instance->handleCaptiveRedirect(); });
    server.on("/success.txt", HTTP_GET,
              []() { instance->handleCaptiveRedirect(); });
    server.on("/fwlink", HTTP_GET,
              []() { instance->handleCaptiveRedirect(); });
    server.on("/redirect", HTTP_GET,
              []() { instance->handleCaptiveRedirect(); });
    server.onNotFound([]() {
        if (instance->provisioningMode)
            instance->handleCaptiveRedirect();
        else
            server.send(404, "text/plain", "Not found");
    });
    server.on("/api/info", HTTP_GET, []() { instance->handleInfo(); });
    server.on("/api/provision", HTTP_OPTIONS, []() { server.send(204); });
    server.on("/api/provision", HTTP_POST, []() { instance->handleProvision(); });
    server.on("/configure", HTTP_POST,
              []() { instance->handleProvisionForm(); });
    server.on("/api/command", HTTP_POST, []() { instance->handleCommand(); });
    server.on("/api/restart", HTTP_POST, []() { instance->handleRestart(); });
    server.on("/api/reboot", HTTP_POST, []() { instance->handleRestart(); });
    server.on("/api/status", HTTP_GET, []() { instance->handleInfo(); });

    connectWifi();
    edgev2fw::begin(server);
    server.begin();
}

bool EdgeNetwork::handleUsbCommand(const String &command)
{
    if (command.startsWith("profile "))
    {
        const String code = command.substring(8);
        bool valid = code.length() > 0 && code.length() <= 64;
        for (unsigned i = 0; valid && i < code.length(); ++i)
        {
            const unsigned char value = static_cast<unsigned char>(code[i]);
            valid = isalnum(value) != 0 || value == '-' || value == '_';
        }
        if (!valid || preferences.putString("profileCode", code) != code.length())
        {
            Serial.println("PROFILE_ERR");
            return true;
        }
        allOutputsOff();
        preferences.remove("deviceKey");
        controllerSecret = "";
        profileCode = code;
        registrationAccepted = false;
        Serial.println("PROFILE_SAVED");
        restartPending = true;
        restartAt = millis() + 1000;
        return true;
    }
    if (command.startsWith("devicekey "))
    {
        allOutputsOff();
        const String candidate = command.substring(10);
        bool valid = candidate.length() == 64;
        for (unsigned i = 0; valid && i < candidate.length(); ++i)
            valid = isxdigit(static_cast<unsigned char>(candidate[i])) != 0;
        if (!valid || preferences.putString("deviceKey", candidate) != candidate.length())
        {
            Serial.println("DEVICE_KEY_ERR");
            return true;
        }
        controllerSecret = candidate;
        Serial.println("DEVICE_KEY_OK");
        return true;
    }
    if (command == "device-info")
    {
        Serial.print("DEVICE_INFO|");
        Serial.print(deviceCode());
        Serial.print('|');
        Serial.print(macAddress());
        Serial.print('|');
        Serial.print(WiFi.localIP());
        Serial.print('|');
        Serial.print(WiFi.isConnected() ? "connected" : "offline");
        Serial.print('|');
        Serial.println(kioskUrl);
        return true;
    }
    if (!command.startsWith("wifi-hotspot "))
        return false;

    const String payload = command.substring(13);
    const int first = payload.indexOf('|');
    const int second = first < 0 ? -1 : payload.indexOf('|', first + 1);
    if (first < 0 || second < 0)
    {
        Serial.println("HOTSPOT_INVALID");
        return true;
    }
    const String nextKioskUrl = payload.substring(0, first);
    const String nextSsid = payload.substring(first + 1, second);
    const String nextPassword = payload.substring(second + 1);
    if (!nextKioskUrl.startsWith("http://") || nextKioskUrl.length() > 64
        || nextKioskUrl.indexOf(' ') >= 0 || nextSsid.isEmpty()
        || nextSsid.length() > 32 || nextPassword.length() < 8
        || nextPassword.length() > 63 || nextPassword.indexOf('\n') >= 0
        || nextPassword.indexOf('\r') >= 0)
    {
        Serial.println("HOTSPOT_INVALID");
        return true;
    }

    allOutputsOff();
    const bool saved = preferences.putString("ssid", nextSsid) == nextSsid.length()
        && preferences.putString("password", nextPassword) == nextPassword.length()
        && preferences.putString("kioskUrl", nextKioskUrl) == nextKioskUrl.length();
    if (!saved)
    {
        Serial.println("HOTSPOT_SAVE_FAILED");
        return true;
    }
    Serial.println("HOTSPOT_SAVED");
    restartPending = true;
    restartAt = millis() + 1000;
    return true;
}

void EdgeNetwork::loop()
{
    if (provisioningMode)
    {
        for (uint8_t i = 0; i < 20; ++i)
            dnsServer.processNextRequest();
    }
    edgev2fw::tick(WiFi.isConnected());
    server.handleClient();
    edgev2fw::tick(WiFi.isConnected());

    if (restartPending && millis() >= restartAt)
    {
        allOutputsOff();
        ESP.restart();
    }

    if (!WiFi.isConnected())
    {
        registrationAccepted = false;
        return;
    }

    registerWithKiosk();
    // Legacy telemetry is not evidence of signed Edge V2 authentication.
    if (!registrationAccepted)
        return;

    if (millis() - lastTelemetryAt < TELEMETRY_INTERVAL_MS)
        return;

    lastTelemetryAt = millis();
    publishTelemetry();
}

void EdgeNetwork::connectWifi()
{
    if (ssid.isEmpty())
    {
        startProvisioningAp();
        return;
    }

    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid.c_str(), password.c_str());
    Serial.print("Connecting WiFi");
    const unsigned long startedAt = millis();
    while (!WiFi.isConnected()
           && millis() - startedAt < WIFI_CONNECT_TIMEOUT_MS)
    {
        delay(500);
        Serial.print(".");
    }

    if (!WiFi.isConnected())
    {
        Serial.println("\nWiFi connection failed");
        startProvisioningAp();
        return;
    }

    Serial.println("\nWiFi connected");
    WiFi.setSleep(false);
    Serial.print("ESP IP: ");
    Serial.println(WiFi.localIP());
}

void EdgeNetwork::startProvisioningAp()
{
    provisioningMode = true;
    WiFi.mode(WIFI_AP);
    WiFi.setSleep(false);
    const bool apUp = WiFi.softAP(apName().c_str(), nullptr, 11);
    dnsServer.setTTL(0);
    dnsServer.start(53, "*", WiFi.softAPIP());
    if (!apUp)
        Serial.println("Provisioning AP failed");
    Serial.print("Provisioning AP: ");
    Serial.println(apName());
    Serial.println("POST /api/provision with ssid, password, kioskUrl");
}

void EdgeNetwork::handleCaptiveRedirect()
{
    server.sendHeader("Location", "http://192.168.4.1/", true);
    server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    server.sendHeader("Pragma", "no-cache");
    server.send(302, "text/html",
                "<html><head><meta http-equiv=\"refresh\" "
                "content=\"0;url=http://192.168.4.1/\"></head></html>");
}

void EdgeNetwork::handleProvisionPage()
{
    String html = R"rawliteral(
<!doctype html>
<html lang="vi">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>CrabSense Kiosk - Cau hinh Wi-Fi</title>
<style>
body{font-family:Arial,sans-serif;background:#eef8f5;color:#173b4d;margin:0;padding:24px}
main{max-width:460px;margin:auto;background:white;border-radius:18px;padding:24px;
box-shadow:0 8px 30px #174b5626}h1{margin-top:0;color:#087f68}
label{display:block;margin-top:16px;font-weight:bold}input{box-sizing:border-box;
width:100%;padding:12px;margin-top:6px;border:1px solid #b7d9d0;border-radius:9px;
font-size:16px}button{width:100%;padding:13px;margin-top:22px;border:0;border-radius:9px;
background:#07866d;color:white;font-size:16px;font-weight:bold}small{color:#607d85}
</style>
<main>
<h1>CrabSense Kiosk</h1>
<p>Cấu hình Wi-Fi cho bộ điều khiển ESP32.</p>
<form method="post" action="/configure">
<label>Wi-Fi trại</label>
<input name="ssid" required placeholder="Tên Wi-Fi">
<label>Mật khẩu Wi-Fi</label>
<input id="password" name="password" type="password" placeholder="Mật khẩu">
<label style="font-weight:normal"><input id="showPassword" type="checkbox"
onchange="password.type=this.checked?'text':'password'"> Hiện mật khẩu</label>
<button type="submit">Lưu và kết nối</button>
</form>
</main>
</html>
)rawliteral";
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "text/html; charset=utf-8", html);
}

void EdgeNetwork::handleProvisionForm()
{
    if (!provisioningMode || !ssid.isEmpty()) { server.send(403); return; }
    const String newSsid = server.arg("ssid");
    const String newPassword = server.arg("password");
    const String newKioskUrl = server.arg("kioskUrl");
    if (newSsid.isEmpty())
    {
        server.send(400, "text/plain; charset=utf-8", "SSID là bắt buộc");
        return;
    }

    preferences.putString("ssid", newSsid);
    preferences.putString("password", newPassword);
    if (!newKioskUrl.isEmpty())
        preferences.putString("kioskUrl", newKioskUrl);
    server.send(200, "text/html; charset=utf-8",
                "<h2>Đã lưu cấu hình</h2><p>ESP đang khởi động lại. "
                "Bạn có thể đóng trang này.</p>");
    restartPending = true;
    restartAt = millis() + 1000;
}

void EdgeNetwork::handleInfo()
{
    JsonDocument doc;
    doc["deviceCode"] = deviceCode();
    doc["apName"] = apName();
    doc["controllerType"] = "ras_controller";
    doc["firmware"] = FIRMWARE_VERSION;
    doc["edgeProtocol"] = 2;
    doc["relayOnEnabled"] = edgev2fw::relayOnEnabled();
    doc["board"] = HARDWARE_MODEL;
    doc["mac"] = macAddress();
    doc["ipAddress"] = WiFi.localIP().toString();
    doc["staIp"] = WiFi.localIP().toString();
    doc["wifiSsid"] = WiFi.SSID();
    doc["kioskUrl"] = kioskUrl;
    doc["connected"] = WiFi.isConnected();
    doc["provisioning"] = provisioningMode;
    doc["provisioned"] = !provisioningMode;
    doc["outputCount"] = getOutputCount();
    doc["sensorCount"] = getFloatCount();

    JsonArray outputs = doc["outputs"].to<JsonArray>();
    for (uint8_t i = 0; i < getOutputCount(); ++i)
    {
        JsonObject item = outputs.add<JsonObject>();
        item["channel"] = i + 1;
        item["gpio"] = getOutputPin(i);
        item["on"] = isOutputEnabled(i + 1);
    }

    JsonArray sensors = doc["sensors"].to<JsonArray>();
    for (uint8_t i = 0; i < getFloatCount(); ++i)
    {
        JsonObject item = sensors.add<JsonObject>();
        const uint8_t pin = getFloatPin(i);
        item["sensorCode"] = getFloatSensorCode(i);
        item["suffix"] = getFloatSensorCode(i);
        item["gpio"] = pin;
        item["interface"] = "GPIO";
        item["channel"] = String("GPIO") + pin;
        item["sensorType"] = "Float";
        item["unit"] = "state";
    }

    String body;
    serializeJson(doc, body);
    server.send(200, "application/json", body);
}

void EdgeNetwork::handleRestart()
{
    server.send(501, "application/json", "{\"success\":false,\"message\":\"Remote restart disabled\"}");
}

void EdgeNetwork::handleProvision()
{
    if (!provisioningMode || !ssid.isEmpty()) { server.send(403); return; }
    JsonDocument doc;
    if (deserializeJson(doc, server.arg("plain")))
    {
        server.send(400, "application/json",
                    "{\"success\":false,\"message\":\"Invalid JSON\"}");
        return;
    }

    const String newSsid = String(doc["ssid"] | "");
    const String newPassword = String(doc["password"] | "");
    const String newKioskUrl = String(doc["kioskUrl"] | "");
    if (newSsid.isEmpty())
    {
        if (newKioskUrl.isEmpty())
        {
            server.send(400, "application/json",
                        "{\"success\":false,\"message\":\"ssid or kioskUrl is required\"}");
            return;
        }
        kioskUrl = newKioskUrl;
        preferences.putString("kioskUrl", kioskUrl);
        lastRegisterAt = 0;
        server.send(200, "application/json",
                    "{\"success\":true,\"message\":\"Kiosk URL saved\"}");
        return;
    }

    preferences.putString("ssid", newSsid);
    preferences.putString("password", newPassword);
    if (!newKioskUrl.isEmpty())
        preferences.putString("kioskUrl", newKioskUrl);

    server.send(200, "application/json",
                "{\"success\":true,\"message\":\"Saved; restarting\"}");
    restartPending = true;
    restartAt = millis() + 1000;
}

void EdgeNetwork::handleCommand()
{
    edgev2fw::handle(server, deviceCode());
}

void EdgeNetwork::registerWithKiosk()
{
    if (lastRegisterAt != 0 && millis() - lastRegisterAt < 15000)
        return;
    lastRegisterAt = millis();
    registrationAccepted = false;

    String base = kioskUrl;
    base.trim();
    while (base.endsWith("/"))
        base.remove(base.length() - 1);
    if (base.isEmpty())
        return;

    JsonDocument doc;
    doc["deviceCode"] = deviceCode();
    doc["controller_id"] = deviceCode();
    doc["mac"] = macAddress();
    doc["firmware"] = FIRMWARE_VERSION;
    doc["edgeProtocol"] = 2;
    doc["relayOnEnabled"] = edgev2fw::relayOnEnabled();
    doc["hardware"] = HARDWARE_MODEL;
    doc["ipAddress"] = WiFi.localIP().toString();
    String payload;
    serializeJson(doc, payload);

    HTTPClient http;
    if (!http.begin(base + "/api/controllers/register"))
        return;
    http.addHeader("Content-Type", "application/json");
    // Kiosk may need up to eight seconds to confirm approval with the BE.
    // Do not lose the one-time device credential to a 400 ms LAN timeout.
    http.setConnectTimeout(3000);
    http.setTimeout(12000);
    const int code = http.POST(payload);
    if (code == 200 || code == 201)
    {
        JsonDocument response;
        if (deserializeJson(response, http.getString()) == DeserializationError::Ok)
        {
            const char *secret = response["secret"];
            if (secret != nullptr && secret[0] != '\0')
            {
                controllerSecret = secret;
                preferences.putString("deviceKey", controllerSecret);
            }
            const char *status = response["status"];
            registrationAccepted = status != nullptr &&
                (strcmp(status, "Approved") == 0 || strcmp(status, "Online") == 0);
        }
    }
    else
    {
        Serial.print("Kiosk register ERR ");
        Serial.println(code);
    }
    http.end();
}

void EdgeNetwork::publishTelemetry()
{
    String base = kioskUrl;
    base.trim();
    while (base.endsWith("/"))
        base.remove(base.length() - 1);

    if (base.isEmpty())
        return;

    JsonDocument doc;
    doc["deviceCode"] = deviceCode();
    doc["mac"] = macAddress();
    doc["ipAddress"] = WiFi.localIP().toString();
    JsonArray readings = doc["readings"].to<JsonArray>();
    for (uint8_t i = 0; i < getFloatCount(); ++i)
    {
        JsonObject reading = readings.add<JsonObject>();
        reading["pin"] = getFloatPin(i);
        reading["val"] = getFloatState(i) ? 1 : 0;
        reading["sensor"] = getFloatSensorCode(i);
        reading["unit"] = "state";
    }
    MeterReading meter{};
    if (latestMeter(&meter))
    {
        auto add = [&](const char *code, float value, const char *unit) {
            JsonObject reading = readings.add<JsonObject>();
            reading["pin"] = 33;
            reading["val"] = value;
            reading["sensor"] = code;
            reading["unit"] = unit;
        };
        add("meter_v", meter.volts, "V");
        add("meter_a", meter.amps, "A");
        add("meter_w", meter.watts, "W");
        add("meter_va", meter.va, "VA");
        add("meter_kwh", meter.kwh, "kWh");
        add("meter_hz", meter.hertz, "Hz");
        add("meter_pf", meter.pf, "%");
        add("meter_min", meter.minutes, "min");
        add("meter_c", meter.celsius, "C");
    }

    String payload;
    serializeJson(doc, payload);
    HTTPClient http;
    if (!http.begin(base + "/api/telemetry"))
        return;
    http.addHeader("Content-Type", "application/json");
    if (!controllerSecret.isEmpty())
        http.addHeader("X-Device-Key", controllerSecret);
    http.setConnectTimeout(300);
    http.setTimeout(400);
    const int code = http.POST(payload);
    if (code != 200 && code != 201)
    {
        Serial.print("Kiosk telemetry ERR ");
        Serial.println(code);
    }
    http.end();
}

String EdgeNetwork::deviceCode() const
{
    if (!profileCode.isEmpty())
        return profileCode;
    // Lấy 4 hex cuối của MAC: mỗi board một mã, tránh trùng khi có nhiều kiosk.
    String mac = WiFi.macAddress();
    mac.replace(":", "");
    if (mac.length() < 4)
    {
        return String(DEVICE_CODE_PREFIX) + "0000";
    }
    String suffix = mac.substring(mac.length() - 4);
    suffix.toUpperCase();
    return String(DEVICE_CODE_PREFIX) + suffix;
}

String EdgeNetwork::apName() const
{
    return deviceCode();
}

String EdgeNetwork::macAddress() const
{
    return WiFi.macAddress();
}
