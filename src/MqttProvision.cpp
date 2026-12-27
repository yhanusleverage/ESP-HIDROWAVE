#include "MqttProvision.h"
#include "Config.h"
#include "DeviceID.h"
#include "ObjectPoolManager.h"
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

// TLS necesita bloque contiguo; 30 KB libres no bastan si el heap está fragmentado.
static const uint32_t MIN_HEAP_FOR_PROVISION = 80000;
// En banco el bloque estable es 40948; 40960 bloqueaba TLS aunque HTTPS acababa de funcionar.
static const uint32_t MIN_CONTIGUOUS_FOR_PROVISION = 36864;

static bool provisionHeapReady() {
    return ESP.getFreeHeap() >= MIN_HEAP_FOR_PROVISION &&
           ESP.getMaxAllocHeap() >= MIN_CONTIGUOUS_FOR_PROVISION;
}

static void logProvisionHeap(const char* why) {
    Serial.printf("[MQTT-PROV] %s heap=%u maxAlloc=%u\n",
                  why,
                  ESP.getFreeHeap(),
                  ESP.getMaxAllocHeap());
}

static bool postProvisionOnce() {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[MQTT-PROV] WiFi desconectado");
        return false;
    }
    if (strlen(MQTT_PASS) < 6) {
        Serial.println("[MQTT-PROV] mqtt_pass ausente");
        return false;
    }
    if (!provisionHeapReady()) {
        logProvisionHeap("heap insuficiente");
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

    ObjectPoolManager* poolMgr = ObjectPoolManager::getInstance();
    WiFiClientSecure* sslClient = nullptr;
    HTTPClient* httpClient = nullptr;
    bool usingPool = false;
    WiFiClientSecure localSsl;
    HTTPClient localHttp;

    if (poolMgr && poolMgr->isInitialized()) {
        sslClient = poolMgr->acquireSSLClient();
        httpClient = poolMgr->acquireHTTPClient(sslClient);
        if (sslClient && httpClient) {
            usingPool = true;
            sslClient->setInsecure();
        } else {
            if (httpClient) {
                poolMgr->releaseHTTPClient(httpClient);
                httpClient = nullptr;
            }
            if (sslClient) {
                poolMgr->releaseSSLClient(sslClient);
                sslClient = nullptr;
            }
        }
    }

    if (!usingPool) {
        localSsl.setInsecure();
        sslClient = &localSsl;
        httpClient = &localHttp;
        Serial.println("[MQTT-PROV] pool SSL no disponible — fallback local");
    }

    auto releaseClients = [&]() {
        if (httpClient) {
            httpClient->end();
        }
        if (sslClient) {
            sslClient->stop();
        }
        delay(50);
        if (usingPool && poolMgr) {
            if (httpClient) {
                poolMgr->releaseHTTPClient(httpClient);
            }
            if (sslClient) {
                poolMgr->releaseSSLClient(sslClient);
            }
        }
    };

    if (!httpClient->begin(*sslClient, url)) {
        Serial.println("[MQTT-PROV] http.begin falhou");
        releaseClients();
        return false;
    }
    httpClient->addHeader("Content-Type", "application/json");
    httpClient->addHeader("apikey", SUPABASE_ANON_KEY);
    httpClient->addHeader("Authorization", String("Bearer ") + SUPABASE_ANON_KEY);
    httpClient->setTimeout(15000);

    Serial.printf("[MQTT-PROV] POST %s device=%s\n", url.c_str(), getDeviceID().c_str());
    const int code = httpClient->POST(payload);
    const String response = httpClient->getString();
    releaseClients();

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

bool provisionMqttBrokerAccessOnce() {
    if (strlen(HIDROWAVE_API_URL) == 0) {
        Serial.println("[MQTT-PROV] HIDROWAVE_API_URL vazio — pulando alta automatica");
        return true;
    }
    return postProvisionOnce();
}

bool provisionMqttBrokerAccess() {
    if (strlen(HIDROWAVE_API_URL) == 0) {
        Serial.println("[MQTT-PROV] HIDROWAVE_API_URL vazio — pulando alta automatica");
        return true;
    }

    for (int attempt = 1; attempt <= 3; attempt++) {
        if (!provisionHeapReady()) {
            logProvisionHeap("aguardando heap TLS");
            delay(400);
        }
        if (postProvisionOnce()) {
            return true;
        }
        Serial.printf("[MQTT-PROV] tentativa %d/3 falhou\n", attempt);
        delay(1500);
    }
    return false;
}
