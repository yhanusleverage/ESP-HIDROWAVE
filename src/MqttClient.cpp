#include "MqttClient.h"
#include "SensorSanitize.h"

#if ENABLE_MQTT

#include <ArduinoJson.h>
#include <string.h>

#ifndef MQTT_HOST
#define MQTT_HOST ""
#endif
#ifndef MQTT_PORT
#define MQTT_PORT 1883
#endif
#ifndef MQTT_USER
#define MQTT_USER ""
#endif
#ifndef MQTT_PASS
#define MQTT_PASS ""
#endif

MqttClientWrapper* MqttClientWrapper::callbackInstance = nullptr;

MqttClientWrapper::MqttClientWrapper()
    : mqtt(wifiClient),
      lastReconnectAttempt(0),
      reconnectIntervalMs(30000),
      webWaitAnchorMs(0),
      webWaitAnchorIntervalMs(0),
      lastFailLogMs(0),
      consecutiveFailCount(0),
      incomingHandler(nullptr),
      incomingHandlerUserData(nullptr) {
    mqtt.setBufferSize(2048);
    mqtt.setKeepAlive(MQTT_KEEPALIVE_SEC);
    wifiClient.setTimeout(MQTT_WIFI_CLIENT_TIMEOUT_SEC);
    lwtPayload[0] = '\0';
}

void MqttClientWrapper::setIncomingHandler(MqttIncomingHandler handler, void* userData) {
    incomingHandler = handler;
    incomingHandlerUserData = userData;
}

void MqttClientWrapper::mqttMessageCallback(char* topic, byte* payload, unsigned int length) {
    if (!callbackInstance || !callbackInstance->incomingHandler || length == 0) {
        return;
    }
    if (length >= 2047) {
        Serial.printf("[MQTT] rx drop topic=%s len=%u (max 2047)\n", topic, length);
        return;
    }
    char buf[2048];
    memcpy(buf, payload, length);
    buf[length] = '\0';
    Serial.printf("[MQTT] rx topic=%s len=%u\n", topic, length);
    callbackInstance->incomingHandler(topic, buf, length, callbackInstance->incomingHandlerUserData);
}

bool MqttClientWrapper::subscribeInboundTopics() {
    if (!mqtt.connected() || commandTopic.length() == 0) {
        return false;
    }
    bool ok = mqtt.subscribe(commandTopic.c_str(), 1);
    if (ok) {
        Serial.printf("[MQTT] subscribe command QoS1 %s\n", commandTopic.c_str());
    } else {
        Serial.println("[MQTT] subscribe command failed");
    }
    if (ecConfigTopic.length() > 0) {
        if (mqtt.subscribe(ecConfigTopic.c_str(), 1)) {
            Serial.printf("[MQTT] subscribe ec/config QoS1 %s\n", ecConfigTopic.c_str());
        } else {
            Serial.println("[MQTT] subscribe ec/config failed");
            ok = false;
        }
    }
    if (phConfigTopic.length() > 0) {
        if (mqtt.subscribe(phConfigTopic.c_str(), 1)) {
            Serial.printf("[MQTT] subscribe ph/config QoS1 %s\n", phConfigTopic.c_str());
        } else {
            Serial.println("[MQTT] subscribe ph/config failed");
            ok = false;
        }
    }
    if (circConfigTopic.length() > 0) {
        if (mqtt.subscribe(circConfigTopic.c_str(), 1)) {
            Serial.printf("[MQTT] subscribe circ/config QoS1 %s\n", circConfigTopic.c_str());
        } else {
            Serial.println("[MQTT] subscribe circ/config failed");
            ok = false;
        }
    }
    if (pumpQuantityTopic.length() > 0) {
        if (mqtt.subscribe(pumpQuantityTopic.c_str(), 1)) {
            Serial.printf("[MQTT] subscribe pump_quantity QoS1 %s\n", pumpQuantityTopic.c_str());
        } else {
            Serial.println("[MQTT] subscribe pump_quantity failed");
            ok = false;
        }
    }
    if (rulesWildcardTopic.length() > 0) {
        if (mqtt.subscribe(rulesWildcardTopic.c_str(), 1)) {
            Serial.printf("[MQTT] subscribe rules/# QoS1 %s\n", rulesWildcardTopic.c_str());
        } else {
            Serial.println("[MQTT] subscribe rules/# failed");
            ok = false;
        }
    }
    if (procedureCmdTopic.length() > 0) {
        if (mqtt.subscribe(procedureCmdTopic.c_str(), 1)) {
            Serial.printf("[MQTT] subscribe procedure/cmd QoS1 %s\n", procedureCmdTopic.c_str());
        } else {
            Serial.println("[MQTT] subscribe procedure/cmd failed");
            ok = false;
        }
    }
    return ok;
}

bool MqttClientWrapper::begin(const String& id) {
    deviceId = id;
    telemetryTopic = String("hidrowave/") + deviceId + "/telemetry";
    levelsTopic = String("hidrowave/") + deviceId + "/levels";
    heartbeatTopic = String("hidrowave/") + deviceId + "/heartbeat";
    statusTopic = String("hidrowave/") + deviceId + "/status";
    commandTopic = String("hidrowave/") + deviceId + "/command";
    ecConfigTopic = String("hidrowave/") + deviceId + "/ec/config";
    phConfigTopic = String("hidrowave/") + deviceId + "/ph/config";
    circConfigTopic = String("hidrowave/") + deviceId + "/circ/config";
    pumpQuantityTopic = String("hidrowave/") + deviceId + "/pump_quantity";
    rulesWildcardTopic = String("hidrowave/") + deviceId + "/rules/#";
    rulesManifestTopic = String("hidrowave/") + deviceId + "/rules/manifest";
    procedureCmdTopic = String("hidrowave/") + deviceId + "/procedure/cmd";
    ecOperationTopic = String("hidrowave/") + deviceId + "/ec_operation";
    doseTopic = String("hidrowave/") + deviceId + "/dose";
    phOperationTopic = String("hidrowave/") + deviceId + "/ph_operation";
    phDoseTopic = String("hidrowave/") + deviceId + "/ph_dose";
    ecMetricTopic = String("hidrowave/") + deviceId + "/ec_metric";
    phMetricTopic = String("hidrowave/") + deviceId + "/ph_metric";
    ecGainTopic = String("hidrowave/") + deviceId + "/ec_gain";
    phGainTopic = String("hidrowave/") + deviceId + "/ph_gain";
    autoSwitchTopic = String("hidrowave/") + deviceId + "/auto_switch";
    phFlowTopic = String("hidrowave/") + deviceId + "/ph_flow";
    phMlTopic = String("hidrowave/") + deviceId + "/ph_ml";
    ecNutrientsTopic = String("hidrowave/") + deviceId + "/ec_nutrients";
    ecDilutionTopic = String("hidrowave/") + deviceId + "/ec_dilution";
    commandAckTopic = String("hidrowave/") + deviceId + "/command_ack";
    ruleExecutedTopic = String("hidrowave/") + deviceId + "/rule_executed";
    procedureFinishedTopic = String("hidrowave/") + deviceId + "/procedure_finished";
    relayStateTopic = String("hidrowave/") + deviceId + "/relay/state";
    mqtt.setServer(MQTT_HOST, MQTT_PORT);
    callbackInstance = this;
    mqtt.setCallback(mqttMessageCallback);

    mqttUsername = String("mqtt_") + deviceId;

    if (strlen(MQTT_HOST) == 0) {
        Serial.println("[MQTT] MQTT_HOST vazio — desabilitado");
        return false;
    }

    StaticJsonDocument<128> lwtDoc;
    lwtDoc["v"] = 1;
    lwtDoc["device_id"] = deviceId;
    lwtDoc["online"] = false;
    serializeJson(lwtDoc, lwtPayload, sizeof(lwtPayload));

    Serial.printf("[MQTT] Broker %s:%d user=%s keepalive=%us\n",
                  MQTT_HOST, MQTT_PORT, mqttUsername.c_str(),
                  static_cast<unsigned>(MQTT_KEEPALIVE_SEC));
    Serial.printf("[MQTT] topics telemetry=%s levels=%s heartbeat=%s status=%s command=%s ec_op=%s dose=%s ph_op=%s ph_dose=%s ec_metric=%s ph_metric=%s ec_gain=%s ph_gain=%s\n",
                  telemetryTopic.c_str(), levelsTopic.c_str(), heartbeatTopic.c_str(), statusTopic.c_str(),
                  commandTopic.c_str(), ecOperationTopic.c_str(), doseTopic.c_str(),
                  phOperationTopic.c_str(), phDoseTopic.c_str(),
                  ecMetricTopic.c_str(), phMetricTopic.c_str(),
                  ecGainTopic.c_str(), phGainTopic.c_str());
    return ensureConnected();
}

void MqttClientWrapper::loop() {
    if (WiFi.status() != WL_CONNECTED) {
        return;
    }
    if (!mqtt.connected()) {
        unsigned long now = millis();
        if (now - lastReconnectAttempt >= reconnectIntervalMs) {
            ensureConnected();
        }
    } else {
        reconnectIntervalMs = 30000;
        consecutiveFailCount = 0;
    }
    mqtt.loop();
}

void MqttClientWrapper::bumpReconnectBackoff() {
    // 30s ? 60s ? 120s ? ? ? m?x 5 min (evita cascata TCP+HTTPS)
    if (reconnectIntervalMs < 300000UL) {
        unsigned long next = reconnectIntervalMs * 2UL;
        if (next < 30000UL) {
            next = 30000UL;
        }
        if (next > 300000UL) {
            next = 300000UL;
        }
        reconnectIntervalMs = next;
    }
    consecutiveFailCount = consecutiveFailCount < 255 ? consecutiveFailCount + 1 : 255;
}

bool MqttClientWrapper::publishOnlineStatus() {
    StaticJsonDocument<128> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["online"] = true;
    doc["fw"] = FIRMWARE_VERSION;

    char payload[128];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    return mqtt.publish(statusTopic.c_str(), payload, true);
}

uint16_t MqttClientWrapper::webLoadWaitSec() const {
    if (mqtt.connected()) {
        webWaitAnchorMs = 0;
        return 0;
    }
    const unsigned long now = millis();
    unsigned long interval = reconnectIntervalMs;
    unsigned long started = 0;
    if (WiFi.status() == WL_CONNECTED && lastReconnectAttempt != 0) {
        started = lastReconnectAttempt;
        webWaitAnchorMs = 0;
    } else {
        if (webWaitAnchorMs == 0 || webWaitAnchorIntervalMs != interval) {
            webWaitAnchorMs = now;
            webWaitAnchorIntervalMs = interval;
        }
        started = webWaitAnchorMs;
    }
    const unsigned long elapsed = now - started;
    if (elapsed >= interval) {
        return 1;
    }
    unsigned long sec = (interval - elapsed + 999UL) / 1000UL;
    if (sec < 1UL) {
        sec = 1UL;
    }
    if (sec > 600UL) {
        sec = 600UL;
    }
    return static_cast<uint16_t>(sec);
}

bool MqttClientWrapper::ensureConnected() {
    if (mqtt.connected()) {
        return true;
    }
    if (WiFi.status() != WL_CONNECTED) {
        return false;
    }

    unsigned long now = millis();
    if (lastReconnectAttempt != 0 && (now - lastReconnectAttempt) < reconnectIntervalMs) {
        return false;
    }
    lastReconnectAttempt = now;

    wifiClient.stop();
    delay(20);

    String clientId = deviceId.length() ? deviceId : "ESP32_HIDRO";
    Serial.printf("[MQTT] Connecting clientId=%s user=%s (backoff=%lus)...\n",
                  clientId.c_str(), mqttUsername.c_str(), reconnectIntervalMs / 1000UL);

    bool ok = mqtt.connect(
        clientId.c_str(),
        mqttUsername.c_str(),
        MQTT_PASS,
        statusTopic.c_str(),
        1,
        true,
        lwtPayload);
    if (ok) {
        Serial.println("[MQTT] Connected (LWT on status topic)");
        reconnectIntervalMs = 30000;
        consecutiveFailCount = 0;
        publishOnlineStatus();
        subscribeInboundTopics();
    } else {
        bumpReconnectBackoff();
        // Rate-limit: 1? fail + depois no m?ximo a cada 60s
        if (consecutiveFailCount <= 1 || (now - lastFailLogMs) >= 60000UL) {
            lastFailLogMs = now;
            Serial.printf("[MQTT] Failed rc=%d ? pr?ximo retry em %lus\n",
                          mqtt.state(), reconnectIntervalMs / 1000UL);
        }
    }
    return ok;
}

bool MqttClientWrapper::publishTelemetry(const MqttTelemetryReading& reading) {
    if (!mqtt.connected()) {
        return false;
    }

    const float waterTemp = sanitizeSensorRange(reading.temperature, MIN_TEMP, MAX_TEMP);
    const float ph = sanitizeSensorRange(reading.ph, MIN_PH, MAX_PH);
    const float ecUsCm = sanitizeSensorRange(reading.ec, MIN_EC, MAX_EC);

#if !HIDRO_DEV_RELAX_SENSORS
    if (isnan(waterTemp) || isnan(ph) || isnan(ecUsCm)) {
        Serial.println("[MQTT] telemetry skipped ? lecturas hidro inv?lidas");
        return false;
    }
#endif

    StaticJsonDocument<512> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
#if HIDRO_DEV_RELAX_SENSORS
    if (reading.tempValid && isValidWaterTempReading(reading.temperature)) {
        doc["temperature"] = reading.temperature;
    } else if (!reading.tempValid) {
        Serial.println("[MQTT] temperature omitted ? invalid or stale");
    }
    if (reading.phValid && isValidPhReading(reading.ph)) {
        doc["ph"] = reading.ph;
    } else if (!reading.phValid) {
        Serial.printf("[MQTT] ph omitted ? valid=%d value=%.3f\n",
                      reading.phValid ? 1 : 0, reading.ph);
    }
    if (reading.ecValid && isfinite(reading.ec) && reading.ec >= MIN_EC && reading.ec <= MAX_EC) {
        const float ecRounded = round(reading.ec * 100.0) / 100.0;
        doc["ec"] = ecRounded;
    } else if (!reading.ecValid) {
        Serial.printf("[MQTT] ec omitted ? valid=%d value=%.0f\n",
                      reading.ecValid ? 1 : 0, reading.ec);
    }
#else
    if (reading.tempValid) {
        doc["temperature"] = waterTemp;
    }
    if (reading.phValid) {
        doc["ph"] = ph;
    }
    if (reading.ecValid) {
        const float ecRounded = round(ecUsCm * 100.0) / 100.0;
        doc["ec"] = ecRounded;
    }
#endif
    doc["water_level_ok"] = reading.waterLevelOk;
    doc["level_1"] = reading.level1Wet;
    doc["level_2"] = reading.level2Wet;
    doc["level_3"] = reading.level3Wet;
    doc["level_4"] = reading.level4Wet;
    if (reading.waterLevel && reading.waterLevel[0]) {
        doc["water_level"] = reading.waterLevel;
    }
#if HIDRO_SIMULATE_WATER_LEVELS
    doc["levels_simulated"] = true;
#else
    doc["levels_simulated"] = reading.levelsSimulated;
#endif
    doc["levels_online"] = reading.levelsOnline;
    if (reading.interlockMode && reading.interlockMode[0]) {
        doc["interlock_mode"] = reading.interlockMode;
    }
    doc["circulation_typed"] = reading.circulationTyped;
    doc["circulation_mix_ok"] = reading.circulationMixOk;
    if (isValidEnvironmentReading(reading.airTemperature, reading.humidity)) {
        doc["air_temp"] = reading.airTemperature;
        doc["humidity"] = reading.humidity;
    }

    // 768: device_id + sensores + L1–L4 + circ; 384 truncaba JSON → bridge no parchaba niveles.
    char payload[768];
    const size_t needed = measureJson(doc);
    if (needed == 0 || needed >= sizeof(payload)) {
        Serial.printf("[MQTT] telemetry JSON too big need=%u\n", static_cast<unsigned>(needed));
        return false;
    }
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(telemetryTopic.c_str(), payload, false);
    if (!published) {
        Serial.println("[MQTT] telemetry publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishLevels(const MqttLevelsReading& reading) {
    if (!mqtt.connected()) {
        return false;
    }

    StaticJsonDocument<384> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["water_level_ok"] = reading.waterLevelOk;
    doc["level_1"] = reading.level1Wet;
    doc["level_2"] = reading.level2Wet;
    doc["level_3"] = reading.level3Wet;
    doc["level_4"] = reading.level4Wet;
    if (reading.waterLevel && reading.waterLevel[0]) {
        doc["water_level"] = reading.waterLevel;
    }
    doc["levels_simulated"] = reading.levelsSimulated;
    doc["levels_online"] = reading.levelsOnline;
    if (reading.interlockMode && reading.interlockMode[0]) {
        doc["interlock_mode"] = reading.interlockMode;
    }
    doc["circulation_typed"] = reading.circulationTyped;
    doc["circulation_mix_ok"] = reading.circulationMixOk;

    char payload[384];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(levelsTopic.c_str(), payload, false);
    if (published) {
        Serial.printf(
            "[MQTT] levels L1=%d L2=%d L3=%d L4=%d wl=%s ok=%d sim=%d online=%d ilock=%s circ=%d/%d\n",
                      reading.level1Wet ? 1 : 0,
                      reading.level2Wet ? 1 : 0,
                      reading.level3Wet ? 1 : 0,
                      reading.level4Wet ? 1 : 0,
                      reading.waterLevel ? reading.waterLevel : "-",
                      reading.waterLevelOk ? 1 : 0,
                      reading.levelsSimulated ? 1 : 0,
                      reading.levelsOnline ? 1 : 0,
                      reading.interlockMode ? reading.interlockMode : "-",
                      reading.circulationTyped ? 1 : 0,
                      reading.circulationMixOk ? 1 : 0);
    } else {
        Serial.println("[MQTT] levels publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishHeartbeat(const MqttHeartbeatReading& reading) {
    if (!mqtt.connected()) {
        return false;
    }

    StaticJsonDocument<384> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["wifi_rssi"] = reading.wifiRssi;
    doc["free_heap"] = reading.freeHeap;
    doc["uptime_seconds"] = reading.uptimeSeconds;
    doc["reboot_count"] = reading.rebootCount;
    doc["firmware_version"] = reading.firmwareVersion;
    doc["ip_address"] = reading.ipAddress;

    char payload[384];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(heartbeatTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] heartbeat heap=%u rssi=%d uptime=%lus reboot=%d\n",
                      reading.freeHeap, reading.wifiRssi,
                      reading.uptimeSeconds, reading.rebootCount);
    } else {
        Serial.println("[MQTT] heartbeat publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishEcOperation(const MqttEcOperationReading& reading) {
    if (!mqtt.connected()) {
        return false;
    }

    StaticJsonDocument<416> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["ec_operation_state"] = reading.state ? reading.state : "idle";
    doc["ec_operation_remaining_sec"] = reading.operationRemainingSec > 0 ? reading.operationRemainingSec : 0;
    doc["ec_operation_cycle_remaining_sec"] =
        reading.operationCycleRemainingSec > 0 ? reading.operationCycleRemainingSec : 0;
    doc["ec_next_check_in_sec"] = reading.nextCheckInSec > 0 ? reading.nextCheckInSec : 0;
    if (reading.hasDilutionProgress) {
        doc["dilution_target_l"] = round(reading.dilutionTargetL * 100.0) / 100.0;
        doc["dilution_progress_l"] = round(reading.dilutionProgressL * 100.0) / 100.0;
        if (isfinite(reading.ecOvershootUs)) {
            doc["ec_overshoot_us"] = round(reading.ecOvershootUs * 100.0) / 100.0;
        }
    }

    char payload[416];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(ecOperationTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] ec_operation %s rem=%ds cycle=%ds next=%ds\n",
                      reading.state ? reading.state : "idle",
                      reading.operationRemainingSec,
                      reading.operationCycleRemainingSec,
                      reading.nextCheckInSec);
    } else {
        Serial.println("[MQTT] ec_operation publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishEcDilution(const MqttEcDilutionReading& reading) {
    if (!mqtt.connected()) {
        return false;
    }

    StaticJsonDocument<384> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["sequence_id"] = reading.sequenceId ? reading.sequenceId : "";
    doc["ec_before"] = round(reading.ecBefore * 100.0) / 100.0;
    doc["ec_setpoint"] = round(reading.ecSetpoint * 100.0) / 100.0;
    doc["volume_target_l"] = round(reading.volumeTargetL * 1000.0) / 1000.0;
    doc["volume_measured_l"] = round(reading.volumeMeasuredL * 1000.0) / 1000.0;
    doc["drain_duration_s"] = round(reading.drainDurationSec * 100.0) / 100.0;
    doc["fill_duration_s"] = round(reading.fillDurationSec * 100.0) / 100.0;
    doc["source"] = reading.source ? reading.source : "manual";

    char payload[384];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(ecDilutionTopic.c_str(), payload, false);
    if (!published) {
        Serial.println("[MQTT] ec_dilution publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishDose(const MqttDoseReading& reading) {
    if (!mqtt.connected()) {
        return false;
    }

    StaticJsonDocument<512> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["sequence_id"] = reading.sequenceId ? reading.sequenceId : "";
    doc["nutrient_name"] = reading.nutrientName ? reading.nutrientName : "";
    doc["relay_number"] = reading.relayNumber;
    doc["dosage_ml"] = round(reading.dosageMl * 1000.0) / 1000.0;
    doc["dosage_time_seconds"] = round(reading.dosageTimeSeconds * 100.0) / 100.0;
    doc["ec_before"] = round(reading.ecBefore * 100.0) / 100.0;
    doc["ec_setpoint"] = round(reading.ecSetpoint * 100.0) / 100.0;
    doc["source"] = reading.source && reading.source[0] ? reading.source : "auto_ec";

    char payload[512];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(doseTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] dose %s %.2f ml relay_index=%d\n",
                      reading.nutrientName ? reading.nutrientName : "?",
                      reading.dosageMl,
                      reading.relayNumber);
    } else {
        Serial.println("[MQTT] dose publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishPhOperation(const MqttPhOperationReading& reading) {
    if (!mqtt.connected()) {
        return false;
    }

    StaticJsonDocument<320> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["ph_operation_state"] = reading.state ? reading.state : "idle";
    doc["ph_operation_remaining_sec"] = reading.operationRemainingSec > 0 ? reading.operationRemainingSec : 0;
    doc["ph_operation_cycle_remaining_sec"] =
        reading.operationCycleRemainingSec > 0 ? reading.operationCycleRemainingSec : 0;
    doc["ph_next_check_in_sec"] = reading.nextCheckInSec > 0 ? reading.nextCheckInSec : 0;

    char payload[320];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(phOperationTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] ph_operation %s rem=%ds cycle=%ds next=%ds\n",
                      reading.state ? reading.state : "idle",
                      reading.operationRemainingSec,
                      reading.operationCycleRemainingSec,
                      reading.nextCheckInSec);
    } else {
        Serial.println("[MQTT] ph_operation publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishPhDose(const MqttPhDoseReading& reading) {
    if (!mqtt.connected()) {
        return false;
    }

    StaticJsonDocument<512> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["sequence_id"] = reading.sequenceId ? reading.sequenceId : "";
    doc["direction"] = reading.direction ? reading.direction : "";
    doc["relay_number"] = reading.relayNumber;
    doc["dosage_ml"] = round(reading.dosageMl * 1000.0) / 1000.0;
    doc["dosage_time_seconds"] = round(reading.dosageTimeSeconds * 100.0) / 100.0;
    doc["ph_before"] = round(reading.phBefore * 100.0) / 100.0;
    doc["ph_setpoint"] = round(reading.phSetpoint * 100.0) / 100.0;
    doc["source"] = reading.source && reading.source[0] ? reading.source : "auto_ph";

    char payload[512];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(phDoseTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] ph_dose %s %.2f ml relay_index=%d\n",
                      reading.direction ? reading.direction : "?",
                      reading.dosageMl,
                      reading.relayNumber);
    } else {
        Serial.println("[MQTT] ph_dose publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishEcMetric(const MqttEcMetricReading& reading) {
    if (!mqtt.connected()) {
        return false;
    }

    StaticJsonDocument<768> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["ec_setpoint"] = round(reading.ecSetpoint * 100.0) / 100.0;
    doc["ec_actual"] = round(reading.ecActual * 100.0) / 100.0;
    doc["ec_error"] = round(reading.ecError * 100.0) / 100.0;
    doc["k_value"] = reading.kValue;
    doc["dosage_ml"] = round(reading.dosageMl * 1000.0) / 1000.0;
    doc["dosage_time_seconds"] = round(reading.dosageTimeSeconds * 100.0) / 100.0;
    doc["base_dose"] = reading.baseDose;
    doc["flow_rate"] = reading.flowRate;
    doc["volume"] = reading.volume;
    doc["total_ml"] = reading.totalMl;
    doc["kp"] = reading.kp;
    doc["auto_enabled"] = reading.autoEnabled;
    doc["adjustment_needed"] = reading.adjustmentNeeded;
    doc["adjustment_applied"] = reading.adjustmentApplied;
    if (reading.sequenceId && reading.sequenceId[0]) {
        doc["sequence_id"] = reading.sequenceId;
    }

    char payload[768];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(ecMetricTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] ec_metric err=%.0f u(t)=%.2fml adj=%d\n",
                      reading.ecError, reading.dosageMl, reading.adjustmentApplied ? 1 : 0);
    } else {
        Serial.println("[MQTT] ec_metric publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishPhMetric(const MqttPhMetricReading& reading) {
    if (!mqtt.connected()) {
        return false;
    }

    StaticJsonDocument<768> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["ph_setpoint"] = round(reading.phSetpoint * 1000.0) / 1000.0;
    float phBeforeMetric = reading.phBefore;
#if HIDRO_DEV_RELAX_SENSORS
    if (isfinite(phBeforeMetric)) {
        if (phBeforeMetric > 99.999f) phBeforeMetric = 99.999f;
        else if (phBeforeMetric < -99.999f) phBeforeMetric = -99.999f;
    }
#endif
    doc["ph_before"] = round(phBeforeMetric * 1000.0) / 1000.0;
    float errorH = reading.errorH;
    if (!isfinite(errorH)) {
        const float linearErr = reading.phSetpoint - reading.phBefore;
        errorH = isfinite(linearErr) ? linearErr * 1e-6f : 0.0f;
    }
    doc["error_h"] = errorH;
    if (reading.direction && reading.direction[0]) {
        doc["direction"] = reading.direction;
    }
    doc["k_acid"] = reading.kAcid;
    doc["k_base"] = reading.kBase;
    doc["k_used"] = reading.kUsed;
    doc["dose_ideal_ml"] = round(reading.doseIdealMl * 1000.0) / 1000.0;
    doc["dose_real_ml"] = round(reading.doseRealMl * 1000.0) / 1000.0;
    doc["dosage_time_seconds"] = round(reading.dosageTimeSeconds * 100.0) / 100.0;
    doc["aggressiveness"] = reading.aggressiveness;
    doc["auto_enabled"] = reading.autoEnabled;
    doc["adjustment_needed"] = reading.adjustmentNeeded;
    doc["adjustment_applied"] = reading.adjustmentApplied;
    if (reading.sequenceId && reading.sequenceId[0]) {
        doc["sequence_id"] = reading.sequenceId;
    }

    char payload[768];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(phMetricTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] ph_metric errH=%.3e u(t)=%.2fml adj=%d\n",
                      reading.errorH, reading.doseRealMl, reading.adjustmentApplied ? 1 : 0);
    } else {
        Serial.println("[MQTT] ph_metric publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishEcGain(float kValue) {
    if (!mqtt.connected() || kValue <= 0.0f) {
        return false;
    }

    StaticJsonDocument<192> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["ts"] = (uint32_t)(millis() / 1000UL);
    doc["k_value"] = round(kValue * 10000.0) / 10000.0;

    char payload[192];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(ecGainTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] ec_gain k_value=%.4f\n", kValue);
    } else {
        Serial.println("[MQTT] ec_gain publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishAutoSwitch(bool hasEc, bool autoEc, bool hasPh, bool autoPh) {
    if (!mqtt.connected() || (!hasEc && !hasPh)) {
        return false;
    }

    StaticJsonDocument<192> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    if (hasEc) {
        doc["auto_ec"] = autoEc;
    }
    if (hasPh) {
        doc["auto_ph"] = autoPh;
    }

    char payload[192];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(autoSwitchTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] auto_switch ec=%s ph=%s\n",
                      hasEc ? (autoEc ? "1" : "0") : "-",
                      hasPh ? (autoPh ? "1" : "0") : "-");
    } else {
        Serial.println("[MQTT] auto_switch publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishHmiLoop(const MqttHmiLoopReading& reading) {
    if (!mqtt.connected() || deviceId.length() == 0) {
        return false;
    }

    StaticJsonDocument<1024> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["volume"] = reading.volume;
    doc["tempo_recirculacao"] = (uint32_t)reading.tempoRecirculacaoSec;
    doc["pulse_ml"] = reading.pulseMl;
    doc["pulse_gap_sec"] = reading.pulseGapSec;
    doc["intervalo_auto_ec"] = reading.intervaloAutoEc;
    doc["intervalo_auto_ph"] = reading.intervaloAutoPh;
    doc["aggressiveness_ec"] = reading.aggressivenessEc;
    doc["aggressiveness_ph"] = reading.aggressivenessPh;
    doc["consumo_ec_24h"] = reading.consumoEc24h;
    doc["consumo_ph_24h"] = reading.consumoPh24h;
    doc["ec_setpoint"] = reading.ecSetpoint;
    doc["tolerance"] = reading.ecTolerance;
    doc["ph_setpoint"] = reading.phSetpoint;
    doc["ph_tolerance"] = reading.phTolerance;
    if (reading.relayPhUp >= 0 && reading.relayPhUp <= 7) {
        doc["relay_ph_up"] = reading.relayPhUp;
    }
    if (reading.relayPhDown >= 0 && reading.relayPhDown <= 7) {
        doc["relay_ph_down"] = reading.relayPhDown;
    }
    if (reading.hasAutoEc) {
        doc["auto_ec"] = reading.autoEc;
    }
    if (reading.hasAutoPh) {
        doc["auto_ph"] = reading.autoPh;
    }
    if (reading.hasDilution) {
        doc["dilution_auto_enabled"] = reading.dilutionAuto;
        if (reading.dilutionDrainRelay >= 0 && reading.dilutionDrainRelay <= 7) {
            doc["dilution_drain_relay"] = reading.dilutionDrainRelay;
        }
        if (reading.dilutionFillRelay >= 0 && reading.dilutionFillRelay <= 7) {
            doc["dilution_fill_relay"] = reading.dilutionFillRelay;
        }
        if (reading.dilutionDrainMac[0]) {
            doc["dilution_drain_slave_mac"] = reading.dilutionDrainMac;
        }
        if (reading.dilutionFillMac[0]) {
            doc["dilution_fill_slave_mac"] = reading.dilutionFillMac;
        }
        JsonArray drainMates = doc.createNestedArray("dilution_drain_mates");
        JsonArray fillMates = doc.createNestedArray("dilution_fill_mates");
        for (int i = 0; i < 3; ++i) {
            if (reading.dilutionDrainMates[i] >= 0 && reading.dilutionDrainMates[i] <= 7) {
                drainMates.add(reading.dilutionDrainMates[i]);
            }
            if (reading.dilutionFillMates[i] >= 0 && reading.dilutionFillMates[i] <= 7) {
                fillMates.add(reading.dilutionFillMates[i]);
            }
        }
    }

    char payload[1024];
    const size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0 || len >= sizeof(payload)) {
        Serial.println("[MQTT] hmi_loop publish failed");
        return false;
    }

    const String topic = String("hidrowave/") + deviceId + "/hmi_loop";
    const bool published = mqtt.publish(topic.c_str(), payload, false);
    if (published) {
        Serial.printf(
            "[MQTT] hmi_loop Aec=%.2f Aph=%.2f consEc=%d consPh=%d sp=%.0f/%.2f "
            "dil=%d dR=%d fR=%d dX=%d,%d,%d fX=%d,%d,%d\n",
            reading.aggressivenessEc,
            reading.aggressivenessPh,
            reading.consumoEc24h ? 1 : 0,
            reading.consumoPh24h ? 1 : 0,
            reading.ecSetpoint,
            reading.phSetpoint,
            reading.dilutionAuto ? 1 : 0,
            reading.dilutionDrainRelay,
            reading.dilutionFillRelay,
            reading.dilutionDrainMates[0],
            reading.dilutionDrainMates[1],
            reading.dilutionDrainMates[2],
            reading.dilutionFillMates[0],
            reading.dilutionFillMates[1],
            reading.dilutionFillMates[2]);
    } else {
        Serial.println("[MQTT] hmi_loop publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishPhMl(bool acid, float mlPerPh) {
    if (!mqtt.connected() || !isfinite(mlPerPh) || mlPerPh < 0.01f) {
        Serial.println("[MQTT] ph_ml publish failed");
        return false;
    }

    StaticJsonDocument<160> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    if (acid) {
        doc["ml_per_ph_unit_acid"] = mlPerPh;
    } else {
        doc["ml_per_ph_unit_base"] = mlPerPh;
    }

    char payload[160];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        Serial.println("[MQTT] ph_ml publish failed");
        return false;
    }

    bool published = mqtt.publish(phMlTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] ph_ml %s=%.2f\n", acid ? "acid" : "base", mlPerPh);
    } else {
        Serial.println("[MQTT] ph_ml publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishEcNutrients(const char* nutrientsJson) {
    if (!mqtt.connected() || !nutrientsJson || nutrientsJson[0] != '[') {
        Serial.println("[MQTT] ec_nutrients publish failed");
        return false;
    }

    static char payload[1800];
    const int wrote = snprintf(payload, sizeof(payload),
                               "{\"v\":1,\"device_id\":\"%s\",\"nutrients\":%s}",
                               deviceId.c_str(), nutrientsJson);
    if (wrote <= 0 || wrote >= static_cast<int>(sizeof(payload))) {
        Serial.println("[MQTT] ec_nutrients publish failed");
        return false;
    }

    int n = 0;
    for (const char* p = nutrientsJson; (p = strstr(p, "\"name\"")) != nullptr; p += 6) {
        ++n;
    }

    const bool published = mqtt.publish(ecNutrientsTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] ec_nutrients n=%d\n", n);
    } else {
        Serial.println("[MQTT] ec_nutrients publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishPhGain(float kAcid, float kBase) {
    if (!mqtt.connected() || kAcid <= 0.0f || kBase <= 0.0f) {
        return false;
    }

    StaticJsonDocument<256> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["ts"] = (uint32_t)(millis() / 1000UL);
    doc["k_acid"] = kAcid;
    doc["k_base"] = kBase;

    char payload[256];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }

    bool published = mqtt.publish(phGainTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] ph_gain k_acid=%.3e k_base=%.3e\n", kAcid, kBase);
    } else {
        Serial.println("[MQTT] ph_gain publish failed");
    }
    return published;
}

static bool phRelayOk(int relay) {
    return relay == -1 || (relay >= 0 && relay <= 7);
}

static void writePhRelayJson(char* buf, size_t n, int relay) {
    if (relay < 0) {
        snprintf(buf, n, "null");
        return;
    }
    snprintf(buf, n, "%d", relay);
}

bool MqttClientWrapper::publishPhFlow(float flowUp, float flowDown, int relayUp, int relayDown,
                                      int release0, int release1) {
    if (!mqtt.connected() ||
        !(flowUp > 0.01f) || !(flowDown > 0.01f) ||
        !phRelayOk(relayUp) || !phRelayOk(relayDown) ||
        (relayUp >= 0 && relayUp == relayDown)) {
        Serial.println("[MQTT] ph_flow publish failed");
        return false;
    }

    char upBuf[8];
    char downBuf[8];
    writePhRelayJson(upBuf, sizeof(upBuf), relayUp);
    writePhRelayJson(downBuf, sizeof(downBuf), relayDown);

    char releaseBuf[16] = "[]";
    const bool r0 = release0 >= 0 && release0 <= 7;
    const bool r1 = release1 >= 0 && release1 <= 7 && release1 != release0;
    if (r0 && r1) {
        snprintf(releaseBuf, sizeof(releaseBuf), "[%d,%d]", release0, release1);
    } else if (r0) {
        snprintf(releaseBuf, sizeof(releaseBuf), "[%d]", release0);
    } else if (r1) {
        snprintf(releaseBuf, sizeof(releaseBuf), "[%d]", release1);
    }

    char payload[256];
    const int wrote = snprintf(
        payload, sizeof(payload),
        "{\"v\":1,\"device_id\":\"%s\",\"flow_rate_ph_up\":%.3f,\"flow_rate_ph_down\":%.3f,"
        "\"relay_ph_up\":%s,\"relay_ph_down\":%s,\"release\":%s}",
        deviceId.c_str(), flowUp, flowDown, upBuf, downBuf, releaseBuf);
    if (wrote <= 0 || wrote >= static_cast<int>(sizeof(payload))) {
        Serial.println("[MQTT] ph_flow publish failed");
        return false;
    }

    const bool published = mqtt.publish(phFlowTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] ph_flow up=%.3f down=%.3f\n", flowUp, flowDown);
    } else {
        Serial.println("[MQTT] ph_flow publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishCommandAck(const MqttCommandAckReading& reading) {
    if (!mqtt.connected() || reading.commandId <= 0) {
        return false;
    }

    StaticJsonDocument<512> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["ts"] = (uint32_t)(millis() / 1000UL);
    doc["id"] = reading.commandId;
    doc["status"] = reading.status ? reading.status : "completed";
    doc["relay_index"] = reading.relayIndex;
    if (reading.action && reading.action[0]) {
        doc["action"] = reading.action;
    }
    doc["current_state"] = reading.currentState;
    if (reading.espnowId > 0) {
        doc["espnow_id"] = reading.espnowId;
    }
    if (reading.slaveMac && reading.slaveMac[0]) {
        doc["slave_mac_address"] = reading.slaveMac;
        if (reading.relayStates && reading.numRelayStates > 0) {
            JsonArray arr = doc.createNestedArray("relay_states");
            uint8_t n = reading.numRelayStates > 8 ? 8 : reading.numRelayStates;
            for (uint8_t i = 0; i < n; i++) {
                arr.add(reading.relayStates[i]);
            }
        }
    }

    char payload[512];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0 || len >= sizeof(payload)) {
        return false;
    }

    bool published = mqtt.publish(commandAckTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] command_ack id=%d relay=%d state=%d status=%s\n",
                      reading.commandId, reading.relayIndex, reading.currentState ? 1 : 0,
                      reading.status ? reading.status : "completed");
    } else {
        Serial.println("[MQTT] command_ack publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishRuleExecuted(const MqttRuleExecutedReading& reading) {
    if (!mqtt.connected() || !reading.event_id || !reading.event_id[0] ||
        !reading.rule_id || !reading.rule_id[0]) {
        return false;
    }

    StaticJsonDocument<384> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["ts"] = (uint32_t)(millis() / 1000UL);
    doc["event_id"] = reading.event_id;
    doc["rule_id"] = reading.rule_id;
    doc["relay_index"] = reading.relay_index;
    if (reading.action && reading.action[0]) {
        doc["action"] = reading.action;
    }
    doc["current_state"] = reading.current_state;
    doc["success"] = reading.success;
    if (reading.duration_sec > 0) {
        doc["duration_s"] = reading.duration_sec;
    }
    if (reading.slave_mac && reading.slave_mac[0]) {
        doc["slave_mac_address"] = reading.slave_mac;
    }

    char payload[384];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0 || len >= sizeof(payload)) {
        return false;
    }

    bool published = mqtt.publish(ruleExecutedTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] rule_executed event=%s rule=%s relay=%d ok=%d\n",
                      reading.event_id, reading.rule_id, reading.relay_index,
                      reading.success ? 1 : 0);
    } else {
        Serial.println("[MQTT] rule_executed publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishProcedureFinished(const MqttProcedureFinishedReading& reading) {
    if (!mqtt.connected() || !reading.event_id || !reading.event_id[0] ||
        !reading.rule_id || !reading.rule_id[0] || !reading.status || !reading.status[0]) {
        return false;
    }

    StaticJsonDocument<384> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["ts"] = (uint32_t)(millis() / 1000UL);
    doc["event_id"] = reading.event_id;
    doc["rule_id"] = reading.rule_id;
    doc["status"] = reading.status;
    if (reading.reason && reading.reason[0]) {
        doc["reason"] = reading.reason;
    }
    if (reading.kind && reading.kind[0]) {
        doc["kind"] = reading.kind;
    }

    char payload[384];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0 || len >= sizeof(payload)) {
        return false;
    }

    bool published = mqtt.publish(procedureFinishedTopic.c_str(), payload, false);
    if (published) {
        Serial.printf("[MQTT] procedure_finished event=%s rule=%s status=%s\n",
                      reading.event_id, reading.rule_id, reading.status);
    } else {
        Serial.println("[MQTT] procedure_finished publish failed");
    }
    return published;
}

bool MqttClientWrapper::publishHmiRuleSet(const char* ruleId, bool enabled) {
    if (!mqtt.connected() || !ruleId || !ruleId[0] || deviceId.length() == 0) {
        return false;
    }
    StaticJsonDocument<192> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["rule_id"] = ruleId;
    doc["enabled"] = enabled ? 1 : 0;
    char payload[192];
    const size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }
    const String topic = String("hidrowave/") + deviceId + "/hmi_rule_set";
    const bool published = mqtt.publish(topic.c_str(), payload, false);
    Serial.printf("[MQTT] hmi_rule_set %s enabled=%d %s\n",
                  ruleId, enabled ? 1 : 0, published ? "ok" : "fail");
    return published;
}

bool MqttClientWrapper::publishHmiRuleDelete(const char* ruleId) {
    if (!mqtt.connected() || !ruleId || !ruleId[0] || deviceId.length() == 0) {
        return false;
    }
    StaticJsonDocument<192> doc;
    doc["v"] = 1;
    doc["op"] = "delete";
    doc["device_id"] = deviceId;
    doc["rule_id"] = ruleId;
    char payload[192];
    const size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }
    const String topic = String("hidrowave/") + deviceId + "/hmi_rule_set";
    const bool published = mqtt.publish(topic.c_str(), payload, false);
    Serial.printf("[MQTT] hmi_rule_set %s op=delete %s\n", ruleId, published ? "ok" : "fail");
    return published;
}

bool MqttClientWrapper::publishHmiRelayName(const char* mac, int relay, const char* name) {
    if (!mqtt.connected() || !mac || !mac[0] || relay < 0 || relay > 7 || deviceId.length() == 0) {
        return false;
    }
    StaticJsonDocument<384> doc;
    doc["v"] = 1;
    doc["op"] = "relay_name";
    doc["device_id"] = deviceId;
    doc["mac"] = mac;
    doc["relay"] = relay;
    doc["name"] = name ? name : "";
    char payload[320];
    const size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }
    const String topic = String("hidrowave/") + deviceId + "/hmi_rule_set";
    const bool published = mqtt.publish(topic.c_str(), payload, false);
    Serial.printf("[MQTT] hmi_rule_set relay_name R%d %s\n", relay + 1, published ? "ok" : "fail");
    return published;
}

bool MqttClientWrapper::publishHmiRuleJson(const char* json) {
    if (!mqtt.connected() || !json || !json[0] || deviceId.length() == 0) {
        return false;
    }
    const String topic = String("hidrowave/") + deviceId + "/hmi_rule_set";
    const bool published = mqtt.publish(topic.c_str(), json, false);
    Serial.printf("[MQTT] hmi_rule_set op=create %s\n", published ? "ok" : "fail");
    return published;
}

bool MqttClientWrapper::publishCircConfig(bool enabled, const char* slaveMac, int relayIndex,
                                          bool forceClear) {
    if (!mqtt.connected() || deviceId.length() == 0 || circConfigTopic.length() == 0) {
        return false;
    }
    StaticJsonDocument<256> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    if (!enabled || forceClear || !slaveMac || strlen(slaveMac) < 11 || relayIndex < 0 ||
        relayIndex >= 8) {
        doc["enabled"] = false;
        doc["slave_mac"] = "";
        doc["relay_index"] = -1;
        doc["force"] = true;
        doc["op"] = "clear";
    } else {
        doc["enabled"] = true;
        doc["slave_mac"] = slaveMac;
        doc["relay_index"] = relayIndex;
    }
    char payload[256];
    const size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0) {
        return false;
    }
    const bool published = mqtt.publish(circConfigTopic.c_str(), payload, true);
    Serial.printf("[MQTT] circ/config retained enabled=%d R%d %s\n",
                  (doc["enabled"] | false) ? 1 : 0,
                  (doc["relay_index"] | -1) + 1,
                  published ? "ok" : "fail");
    return published;
}

bool MqttClientWrapper::publishRelayState(const MqttRelayStateReading& reading) {
    if (!mqtt.connected()) {
        return false;
    }

    StaticJsonDocument<512> doc;
    doc["v"] = 1;
    doc["device_id"] = deviceId;
    doc["ts"] = (uint32_t)(millis() / 1000UL);

    if (reading.masterStates && reading.masterCount > 0) {
        JsonArray master = doc.createNestedArray("master");
        uint8_t n = reading.masterCount > 16 ? 16 : reading.masterCount;
        for (uint8_t i = 0; i < n; i++) {
            master.add(reading.masterStates[i] ? 1 : 0);
        }
    }

    if (reading.slaveMac && reading.slaveMac[0]) {
        doc["slave_mac_address"] = reading.slaveMac;
        if (!reading.omitRelayStates && reading.slaveStates && reading.slaveCount > 0) {
            JsonArray states = doc.createNestedArray("relay_states");
            uint8_t n = reading.slaveCount > 8 ? 8 : reading.slaveCount;
            for (uint8_t i = 0; i < n; i++) {
                states.add(reading.slaveStates[i]);
            }
            if (reading.slaveHasTimers) {
                JsonArray timers = doc.createNestedArray("relay_has_timers");
                for (uint8_t i = 0; i < n; i++) {
                    timers.add(reading.slaveHasTimers[i]);
                }
            }
            if (reading.slaveRemainingTimes) {
                JsonArray rem = doc.createNestedArray("relay_remaining_times");
                for (uint8_t i = 0; i < n; i++) {
                    rem.add(reading.slaveRemainingTimes[i]);
                }
            }
        }
        if (reading.hasLinkMeta) {
            doc["link_online"] = reading.linkOnline;
            doc["link_last_seen_s"] = reading.linkLastSeenS;
        }
        if (reading.heartbeat) {
            doc["heartbeat"] = true;
        }
    }

    char payload[512];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    if (len == 0 || len >= sizeof(payload)) {
        return false;
    }

    bool published = mqtt.publish(relayStateTopic.c_str(), payload, false);
    if (published) {
        Serial.println("[MQTT] relay/state published");
    } else {
        Serial.println("[MQTT] relay/state publish failed");
    }
    return published;
}

#endif
