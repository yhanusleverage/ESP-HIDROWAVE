#include "MqttProvision.h"
#include "Config.h"
#include "DeviceID.h"
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#ifndef HIDROWAVE_API_URL
#define HIDROWAVE_API_URL ""
#endif
#ifndef MQTT_PASS
#define MQTT_PASS ""
#endif
#ifndef SUPABASE_ANON_KEY
#define SUPABASE_ANON_KEY ""
#endif

static bool postProvisionOnce() {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[MQTT-PROV] WiFi desconectado");
        return false;
    }
    if (ESP.getFreeHeap() < 30000) {
        Serial.println("[MQTT-PROV] heap baixo");
        return false;
    }
    if (strlen(MQTT_PASS) < 6) {
        Serial.println("[MQTT-PROV] mqtt_pass ausente");
        return false;
    }

    String base = String(HIDROWAVE_API_URL);
    while (base.endsWith("/")) {
        base.remove(base.length() - 1);
    }
    const String url = base + "/api/device/mqtt-provision";

    StaticJsonDocument<256> doc;
    doc["device_id"] = getDeviceID();
    doc["mac_address"] = getFullMAC();
    doc["mqtt_pass"] = MQTT_PASS;
    String payload;
    serializeJson(doc, payload);

    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    if (!http.begin(client, url)) {
        Serial.println("[MQTT-PROV] http.begin falhou");
        return false;
    }
    http.addHeader("Content-Type", "application/json");
    http.addHeader("apikey", SUPABASE_ANON_KEY);
    http.addHeader("Authorization", String("Bearer ") + SUPABASE_ANON_KEY);
    http.setTimeout(15000);

    Serial.printf("[MQTT-PROV] POST %s device=%s\n", url.c_str(), getDeviceID().c_str());
    const int code = http.POST(payload);
    const String response = http.getString();
    http.end();

    if (code == 200) {
        Serial.println("[MQTT-PROV] ok");
        return true;
    }
    Serial.printf("[MQTT-PROV] HTTP %d\n", code);
    if (response.length() > 0 && response.length() < 180) {
        Serial.println(response);
    }
    return false;
}

bool provisionMqttBrokerAccess() {
    if (strlen(HIDROWAVE_API_URL) == 0) {
        Serial.println("[MQTT-PROV] HIDROWAVE_API_URL vazio — pulando alta automatica");
        return true;
    }

    for (int attempt = 1; attempt <= 3; attempt++) {
        if (postProvisionOnce()) {
            return true;
        }
        Serial.printf("[MQTT-PROV] tentativa %d/3 falhou\n", attempt);
        delay(1500);
    }
    return false;
}
