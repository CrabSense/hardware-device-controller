#include "EdgeV2.h"
#include "EdgeV2Core.h"
#include "CapabilityManifest.h"
#include "../drivers/DeviceController.h"
#include "../drivers/FloatController.h"
#include "../drivers/PowerMeter.h"
#include <cmath>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <mbedtls/md.h>
#include <time.h>
#include <WiFi.h>
#include <esp_timer.h>

namespace {
Preferences nvs;
String key;
bool storageOk = false;
bool capabilityOk = false;
bool authenticated = false;
uint64_t marks[edgev2::MAX_OUTPUTS] = {};
unsigned long heartbeatAt = 0;
bool heartbeatValid = false;
uint64_t lastHeartbeatEpoch = 0;
constexpr unsigned long WATCHDOG_MS = 8000;
constexpr uint64_t MIN_EPOCH = 1700000000ULL;
bool permitOn(unsigned channel) { return channel >= 1 && channel <= getOutputCount(); }
String signature(const String& body) {
    unsigned char digest[32];
    const auto* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md || mbedtls_md_hmac(md, reinterpret_cast<const unsigned char*>(key.c_str()), key.length(),
            reinterpret_cast<const unsigned char*>(body.c_str()), body.length(), digest) != 0) return "";
    char hex[65]; for (unsigned i=0;i<32;++i) snprintf(hex+2*i,3,"%02x",digest[i]);
    return String(hex);
}
bool same(const String& a, const String& b) {
    if (a.length()!=64 || b.length()!=64) return false;
    unsigned char diff=0; for(unsigned i=0;i<64;++i) diff |= a[i]^b[i]; return diff==0;
}
bool validKey(const String& s) {
    if(s.length()!=64) return false;
    for(unsigned i=0;i<s.length();++i) if (!((s[i]>='0'&&s[i]<='9')||(s[i]>='a'&&s[i]<='f'))) return false;
    return true;
}
String slot(unsigned ch) { return String("seq")+ch; }
struct BoardIO : edgev2::IO {
    uint64_t high(unsigned ch) override { return marks[ch-1]; }
    bool persist(unsigned ch, uint64_t seq) override {
        if (!storageOk || nvs.putULong64(slot(ch).c_str(),seq)!=sizeof(uint64_t) || nvs.getULong64(slot(ch).c_str(),0)!=seq) { storageOk=false; return false; }
        marks[ch-1]=seq; return true;
    }
    bool state(unsigned ch) override { return isOutputEnabled(ch); }
    bool write(unsigned ch,bool on) override { return (!on || (heartbeatValid && permitOn(ch))) && setOutput(ch,on); }
    void safeOff() override { allOutputsOff(); heartbeatValid=false; }
} board;
void reply(WebServer& server, JsonDocument& d, int status) {
    String body; serializeJson(d,body); String sig=signature(body);
    if(sig.length()==64) server.sendHeader("X-Kiosk-Signature",sig);
    server.send(status,"application/json",body);
}
void reject(WebServer& server,int code,const char* reason) { JsonDocument d; d["success"]=false; d["message"]=reason; reply(server,d,code); }
}
namespace edgev2fw {
bool relayOnEnabled() { return storageOk && capabilityOk && authenticated && heartbeatValid; }
void begin(WebServer& server) {
    allOutputsOff(); storageOk=getOutputCount()>0 && getOutputCount()<=edgev2::MAX_OUTPUTS && nvs.begin("edgev2",false);
    if(storageOk) {
        key=nvs.getString("key","");
        bool commissioned=nvs.getBool("commissioned",false);
        authenticated=commissioned && validKey(key);
        capabilityOk=initializeCapabilityManifest(nvs);
        const unsigned count=getOutputCount();
        // The legacy deployed profile has four sequence slots. On append-only
        // expansion never recreate a missing old slot or reset its sequence.
        unsigned previous=commissioned ? nvs.getUInt("slotCount",4) : 0;
        if(previous>count || previous>edgev2::MAX_OUTPUTS || (commissioned && !previous)) storageOk=false;
        uint64_t floor=0;
        if(storageOk) for(unsigned i=1;i<=previous;++i) {
            if(!nvs.isKey(slot(i).c_str())) {storageOk=false;break;}
            marks[i-1]=nvs.getULong64(slot(i).c_str(),UINT64_MAX);
            if(marks[i-1]>INT64_MAX) {storageOk=false;break;}
            if(marks[i-1]>floor) floor=marks[i-1];
        }
        if(storageOk && commissioned) {
            for(unsigned i=previous+1;i<=count;++i) {
                const String name=slot(i);
                uint64_t value=nvs.getULong64(name.c_str(),floor);
                if(value<floor || value>INT64_MAX || nvs.putULong64(name.c_str(),value)!=sizeof(uint64_t)
                    || nvs.getULong64(name.c_str(),UINT64_MAX)!=value) {storageOk=false;break;}
                marks[i-1]=value;
            }
            if(storageOk && previous!=count && nvs.putUInt("slotCount",count)!=sizeof(uint32_t)) storageOk=false;
        }
        if(!commissioned && !key.isEmpty()) storageOk=false;
    }
    const char* headers[]={"X-Kiosk-Signature"}; server.collectHeaders(headers,1);
    configTime(0,0,"pool.ntp.org","time.nist.gov");
}
void tick(bool connected) {
    if(!connected || !heartbeatValid || millis()-heartbeatAt>=WATCHDOG_MS || time(nullptr)<static_cast<time_t>(MIN_EPOCH)) {
        allOutputsOff(); heartbeatValid=false;
    }
    for(unsigned ch=1;ch<=getOutputCount();++ch) if(isOutputEnabled(ch) && !permitOn(ch)) { allOutputsOff(); heartbeatValid=false; }
}
bool serial(const String& line) {
    if(!line.startsWith("edgekey ")) return false;
    allOutputsOff(); heartbeatValid=false;
    String candidate=line.substring(8); candidate.trim();
    if(!storageOk || !capabilityOk || !validKey(candidate) || !key.isEmpty() || nvs.getBool("commissioned",false)) { Serial.println("ERR edge key provisioning denied"); return true; }
    for(unsigned ch=1;ch<=getOutputCount();++ch) if(nvs.putULong64(slot(ch).c_str(),0)!=sizeof(uint64_t)) { storageOk=false; Serial.println("ERR sequence storage"); return true; }
    if(nvs.putUInt("slotCount",getOutputCount())!=sizeof(uint32_t) || !nvs.putBool("commissioned",true) || nvs.putString("key",candidate)!=candidate.length()) {storageOk=false; Serial.println("ERR key storage"); return true;}
    key=candidate; authenticated=true; capabilityOk=initializeCapabilityManifest(nvs); Serial.println("OK edge key provisioned"); return true;
}
void handle(WebServer& server,const String& deviceCode) {
    if(!authenticated || !capabilityOk || !validKey(key)) { reject(server,503,"not_commissioned"); return; }
    String body=server.arg("plain");
    if(body.length()>2048 || !same(signature(body),server.header("X-Kiosk-Signature"))) { reject(server,401,"invalid_signature"); return; }
    JsonDocument doc;
    if(deserializeJson(doc,body) || String(doc["deviceCode"]|"")!=deviceCode || (doc["protocol"]|0)!=2) {reject(server,400,"invalid_envelope");return;}
    const time_t clock=time(nullptr);
    if(clock<static_cast<time_t>(MIN_EPOCH) || !doc["expiresEpoch"].is<uint64_t>()) {reject(server,409,"clock_or_expiry_invalid");return;}
    uint64_t now=static_cast<uint64_t>(clock), expires=doc["expiresEpoch"].as<uint64_t>();
    if(expires<=now || expires-now>60) {
        JsonDocument error;
        error["success"]=false;
        error["message"]="expired_or_invalid_deadline";
        error["serverEpoch"]=now;
        reply(server,error,409);
        return;
    }
    String kind=doc["kind"]|""; String nonce=doc["nonce"]|"";
    if(nonce.length()!=36) {reject(server,400,"nonce_required");return;}
    JsonDocument out; out["nonce"]=nonce; out["deviceCode"]=deviceCode; out["protocol"]=2;
    bool success=false; const char* result="invalid_command";
    if(kind=="heartbeat") {
        if(expires-now<=5 && expires>lastHeartbeatEpoch) {lastHeartbeatEpoch=expires; heartbeatAt=millis(); heartbeatValid=true; success=true; result="heartbeat";}
        else result="stale_heartbeat";
    } else if(kind=="sensor-read") {
        // Read-only command; no relay state changes or persistent sequence writes.
        String code=doc["sensorCode"]|"", port=doc["portCode"]|"", unit=doc["unit"]|"";
        out["sensorCode"]=code; out["portCode"]=port;
        if(!doc["inventoryRevision"].is<uint32_t>() || doc["inventoryRevision"].as<uint32_t>()!=capabilityRecord.version) {
            result="inventory_revision_mismatch";
        } else {
            float value=0; uint64_t measured=now; const char* expectedUnit=nullptr;
            for(unsigned i=0;i<getFloatCount();++i) {
                char portCode[16]; snprintf(portCode,sizeof(portCode),"IN-%02u",i+1);
                if(port==portCode && code==getFloatSensorCode(i)) {
                    bool state=false; expectedUnit="state";
                    success=readFloatSample(i,&state); value=state?1:0;
                    measured=static_cast<uint64_t>(time(nullptr)); break;
                }
            }
              if(port=="UART2-01" && String(doc["busAddress"]|"")==String(AC301_SLAVE_ADDR)) {
                // Only the existing AC301 driver's decoded metrics; no arbitrary Modbus register reads.
                String metric=doc["busRegister"]|"";
                MeterReading reading{};
                if(metric==code && latestMeterSample(&reading,&measured)) {
                    if(code=="meter_v"){value=reading.volts;expectedUnit="V";}
                    else if(code=="meter_a"){value=reading.amps;expectedUnit="A";}
                    else if(code=="meter_w"){value=reading.watts;expectedUnit="W";}
                    else if(code=="meter_va"){value=reading.va;expectedUnit="VA";}
                    else if(code=="meter_kwh"){value=reading.kwh;expectedUnit="kWh";}
                    else if(code=="meter_hz"){value=reading.hertz;expectedUnit="Hz";}
                    else if(code=="meter_pf"){value=reading.pf;expectedUnit="%";}
                    else if(code=="meter_min"){value=reading.minutes;expectedUnit="min";}
                    else if(code=="meter_c"){value=reading.celsius;expectedUnit="C";}
                    success=expectedUnit!=nullptr;
                }
            }
            if(!success || !expectedUnit || unit!=expectedUnit || !std::isfinite(value)) {
                success=false;result="sensor_unavailable_or_unit_mismatch";
            } else {
                out["value"]=value;out["unit"]=expectedUnit;out["measuredEpoch"]=measured;
                result="sensor_read";
            }
        }
    } else if(kind=="command") {
        if(!storageOk) {reject(server,503,"sequence_storage_not_verified");return;}
        String id=doc["id"]|"", attempt=doc["deliveryAttemptId"]|"", cmd=doc["command"]|"";
        out["id"]=id; out["deliveryAttemptId"]=attempt;
        if(id.length()!=36 || attempt.length()!=36 || !doc["commandSequence"].is<uint64_t>() || !doc["channel"].is<unsigned>()) {reject(server,400,"invalid_command_fields");return;}
        uint64_t seq=doc["commandSequence"].as<uint64_t>(); unsigned ch=doc["channel"].as<unsigned>(); out["commandSequence"]=seq;
        if(!doc["inventoryRevision"].is<uint32_t>() || doc["inventoryRevision"].as<uint32_t>()!=capabilityRecord.version) {
            out["success"]=false; out["message"]="inventory_revision_mismatch"; reply(server,out,200); return;
        }
        if(seq>INT64_MAX || (cmd!="on"&&cmd!="off"&&cmd!="alloff")) {reject(server,400,"invalid_command");return;}
        auto r=edgev2::execute(board,getOutputCount(),ch,seq,cmd=="on",cmd=="alloff");
        success=r==edgev2::Result::Applied||r==edgev2::Result::Duplicate; result=edgev2::message(r);
    }
    out["success"]=success; out["message"]=result;
    if(kind=="heartbeat" && success) { appendCapabilityManifest(out["capabilities"].to<JsonObject>(), deviceCode); out["commandStorageReady"]=storageOk; out["sensorReadSupported"]=true;
        // Optional signed health evidence; independent of layout and control authorization.
        if(WiFi.status()==WL_CONNECTED) out["rssiDbm"]=WiFi.RSSI();
        out["freeHeapBytes"]=ESP.getFreeHeap();
        out["uptimeSeconds"]=static_cast<uint64_t>(esp_timer_get_time())/1000000ULL; }
    JsonArray states=out["outputs"].to<JsonArray>(); for(unsigned i=1;i<=getOutputCount();++i) {auto item=states.add<JsonObject>();item["channel"]=i;item["on"]=isOutputEnabled(i);}
    reply(server,out,200);
}
}
