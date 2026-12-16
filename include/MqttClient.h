#ifndef MQTT_CLIENT_H
#define MQTT_CLIENT_H

#include <Arduino.h>
#include "Config.h"

struct MqttTelemetryReading {
    float temperature;   // água (hydro_measurements)
    float ph;
    float ec;            // µS/cm (canónico)
    bool waterLevelOk;
    bool level1Wet;
    bool level2Wet;
    bool level3Wet;
    bool level4Wet;
    const char* waterLevel;  // vazio|baixo|medio|medio_alto|alto
    const char* interlockMode;  // normal|carrera|indep (nullable ok)
    float airTemperature;  // ambiente (environment_data)
    float humidity;
    bool phValid;      // lectura fresca y plausible (no caché stale)
    bool ecValid;
    bool tempValid;
    bool circulationTyped;
    bool circulationMixOk;
    bool levelsSimulated;  // compile HIDRO_SIMULATE_WATER_LEVELS
    bool levelsOnline;     // PCF niveles I2C OK
};

struct MqttHeartbeatReading {
    int wifiRssi;
    uint32_t freeHeap;
    unsigned long uptimeSeconds;
    int rebootCount;
    String firmwareVersion;
    String ipAddress;
};

struct MqttEcOperationReading {
    const char* state;
    int operationRemainingSec;
    int operationCycleRemainingSec;
    int nextCheckInSec;
    float dilutionTargetL;
    float dilutionProgressL;
    float ecOvershootUs;
    bool hasDilutionProgress;
};

struct MqttEcDilutionReading {
    const char* sequenceId;
    float ecBefore;
    float ecSetpoint;
    float volumeTargetL;
    float volumeMeasuredL;
    float drainDurationSec;
    float fillDurationSec;
    const char* source;
};

struct MqttDoseReading {
    const char* sequenceId;
    const char* nutrientName;
    int relayNumber;
    float dosageMl;
    float dosageTimeSeconds;
    float ecBefore;
    float ecSetpoint;
    const char* source;
};

struct MqttPhOperationReading {
    const char* state;
    int operationRemainingSec;
    int operationCycleRemainingSec;
    int nextCheckInSec;
};

/** hidrowave/{id}/levels — evento on-change L1–L4 (PATCH device_status) */
struct MqttLevelsReading {
    bool waterLevelOk;
    bool level1Wet;
    bool level2Wet;
    bool level3Wet;
    bool level4Wet;
    const char* waterLevel;
    bool levelsSimulated;
    bool levelsOnline;  // PCF I2C OK (false = offline, no inventar)
    const char* interlockMode;  // normal|carrera|indep
    bool circulationTyped;
    bool circulationMixOk;
};

struct MqttPhDoseReading {
    const char* sequenceId;
    const char* direction;
    int relayNumber;
    float dosageMl;
    float dosageTimeSeconds;
    float phBefore;
    float phSetpoint;
    const char* source;
};

struct MqttEcMetricReading {
    float ecSetpoint;
    float ecActual;
    float ecError;
    float kValue;
    float dosageMl;
    float dosageTimeSeconds;
    float baseDose;
    float flowRate;
    float volume;
    float totalMl;
    float kp;
    bool autoEnabled;
    bool adjustmentNeeded;
    bool adjustmentApplied;
    const char* sequenceId;
};

struct MqttPhMetricReading {
    float phSetpoint;
    float phBefore;
    float errorH;
    const char* direction;
    float kAcid;
    float kBase;
    float kUsed;
    float doseIdealMl;
    float doseRealMl;
    float dosageTimeSeconds;
    float aggressiveness;
    bool autoEnabled;
    bool adjustmentNeeded;
    bool adjustmentApplied;
    const char* sequenceId;
};

/** hidrowave/{id}/rule_executed — DE local → bridge INSERT relay_commands (completed) */
struct MqttRuleExecutedReading {
    const char* event_id;
    const char* rule_id;
    int relay_index;
    const char* action;
    bool current_state;
    bool success;
    uint32_t duration_sec;
    const char* slave_mac;
};

/** hidrowave/{id}/procedure_finished — ScriptRunner Complete/Aborted */
struct MqttProcedureFinishedReading {
    const char* event_id;
    const char* rule_id;
    const char* status;  // completed | aborted
    const char* reason;
    const char* kind;
};

/** hidrowave/{id}/command_ack — bridge → complete_relay_command */
struct MqttCommandAckReading {
    int commandId;
    const char* status;
    int relayIndex;
    const char* action;
    bool currentState;
    const char* slaveMac;
    const bool* relayStates;
    uint8_t numRelayStates;
    uint32_t espnowId;
};

/** hidrowave/{id}/hmi_loop — bridge → PATCH ec_config_view y ph_config_view. */
struct MqttHmiLoopReading {
    float volume;
    unsigned long tempoRecirculacaoSec;
    float pulseMl;
    float pulseGapSec;
    int intervaloAutoEc;
    int intervaloAutoPh;
    float aggressivenessEc;
    float aggressivenessPh;
    bool consumoEc24h;
    bool consumoPh24h;
    float ecSetpoint;
    float ecTolerance;
    float phSetpoint;
    float phTolerance;
    int relayPhUp;
    int relayPhDown;
    bool hasAutoEc;
    bool autoEc;
    bool hasAutoPh;
    bool autoPh;
    bool hasDilution;
    bool dilutionAuto;
    int dilutionDrainRelay;
    int dilutionFillRelay;
    char dilutionDrainMac[18];
    char dilutionFillMac[18];
    int dilutionDrainMates[3];
    int dilutionFillMates[3];
};

/** hidrowave/{id}/relay/state — doc mqtt/04 §3.4 */
struct MqttRelayStateReading {
    const bool* masterStates;
    uint8_t masterCount;
    const char* slaveMac;
    const bool* slaveStates;
    const bool* slaveHasTimers;
    const int* slaveRemainingTimes;
    uint8_t slaveCount;
    bool linkOnline;
    uint16_t linkLastSeenS;
    bool heartbeat;
    bool hasLinkMeta;
    /** Heartbeat link-only: omit relay_states[] so cloud cache is not overwritten */
    bool omitRelayStates;
};

typedef void (*MqttIncomingHandler)(const char* topic, const char* payload, size_t length, void* userData);

#if ENABLE_MQTT

#include <WiFi.h>
#include <PubSubClient.h>

class MqttClientWrapper {
public:
    MqttClientWrapper();

    bool begin(const String& deviceId);
    void loop();

    bool isConnected() const { return mqtt.connected(); }
    /** Segundos hasta el próximo intento MQTT. 0 = ya conectado a la web. */
    uint16_t webLoadWaitSec() const;
    bool publishTelemetry(const MqttTelemetryReading& reading);
    bool publishLevels(const MqttLevelsReading& reading);
    bool publishHeartbeat(const MqttHeartbeatReading& reading);
    bool publishEcOperation(const MqttEcOperationReading& reading);
    bool publishEcDilution(const MqttEcDilutionReading& reading);
    bool publishDose(const MqttDoseReading& reading);
    bool publishPhOperation(const MqttPhOperationReading& reading);
    bool publishPhDose(const MqttPhDoseReading& reading);
    bool publishEcMetric(const MqttEcMetricReading& reading);
    bool publishPhMetric(const MqttPhMetricReading& reading);
    /** hidrowave/{id}/ec_gain — bridge → PATCH ec_config_view.k_value */
    bool publishEcGain(float kValue);
    /** hidrowave/{id}/ec_nutrients — bridge → PATCH ec_config_view.nutrients. JSON array. */
    bool publishEcNutrients(const char* nutrientsJson);
    /** hidrowave/{id}/ph_gain — bridge → PATCH ph_config_view k_acid/k_base */
    bool publishPhGain(float kAcid, float kBase);
    /** hidrowave/{id}/auto_switch — bridge → PATCH auto_enabled en ec/ph config. */
    bool publishAutoSwitch(bool hasEc, bool autoEc, bool hasPh, bool autoPh);
    /** hidrowave/{id}/hmi_loop — bridge → PATCH la config que la web muestra en Auto EC/pH. */
    bool publishHmiLoop(const MqttHmiLoopReading& reading);
    /** hidrowave/{id}/ph_flow — bridge → PATCH ph_config_view caudales y relés. ml/s, relé desde 0. -1 = sin bomba. */
    bool publishPhFlow(float flowUp, float flowDown, int relayUp, int relayDown,
                       int release0 = -1, int release1 = -1);
    /** hidrowave/{id}/ph_ml — bridge → PATCH ml_per_ph_unit_acid o _base. ml por punto, sin litros. */
    bool publishPhMl(bool acid, float mlPerPh);
    bool publishCommandAck(const MqttCommandAckReading& reading);
    /** hidrowave/{id}/rule_executed — espejo historial DE local (fire-and-forget) */
    bool publishRuleExecuted(const MqttRuleExecutedReading& reading);
    /** hidrowave/{id}/procedure_finished — fin de procedimiento ScriptRunner */
    bool publishProcedureFinished(const MqttProcedureFinishedReading& reading);
    bool publishRelayState(const MqttRelayStateReading& reading);
    /** hidrowave/{id}/hmi_rule_set — el bridge actualiza decision_rules.enabled */
    bool publishHmiRuleSet(const char* ruleId, bool enabled);
    /** hidrowave/{id}/hmi_rule_set op=delete */
    bool publishHmiRuleDelete(const char* ruleId);
    /** hidrowave/{id}/hmi_rule_set op=create. json ya serializado. */
    bool publishHmiRuleJson(const char* json);
    /** hidrowave/{id}/hmi_rule_set op=relay_name. El bridge escribe relay_slaves.relay_names. */
    bool publishHmiRelayName(const char* mac, int relay, const char* name);
    /**
     * hidrowave/{id}/circ/config retained — cura tipagem en el broker (y alinea HMI/web).
     * forceClear=true publica enabled=false con force/op=clear.
     */
    bool publishCircConfig(bool enabled, const char* slaveMac, int relayIndex,
                           bool forceClear = false);

    void setIncomingHandler(MqttIncomingHandler handler, void* userData);

private:
    WiFiClient wifiClient;
    mutable PubSubClient mqtt;
    String deviceId;
    String mqttUsername;
    String telemetryTopic;
    String levelsTopic;
    String heartbeatTopic;
    String statusTopic;
    String commandTopic;
    String ecConfigTopic;
    String phConfigTopic;
    String circConfigTopic;
    String pumpQuantityTopic;
    String rulesWildcardTopic;
    String rulesManifestTopic;
    String procedureCmdTopic;
    String ecOperationTopic;
    String doseTopic;
    String phOperationTopic;
    String phDoseTopic;
    String ecMetricTopic;
    String phMetricTopic;
    String ecGainTopic;
    String phGainTopic;
    String autoSwitchTopic;
    String phFlowTopic;
    String phMlTopic;
    String ecNutrientsTopic;
    String ecDilutionTopic;
    String commandAckTopic;
    String ruleExecutedTopic;
    String procedureFinishedTopic;
    String relayStateTopic;
    char lwtPayload[128];
    unsigned long lastReconnectAttempt;
    unsigned long reconnectIntervalMs;
    /** Cuenta atrás antes del primer intento, para no repetir 30 s en cada telemetría. */
    mutable unsigned long webWaitAnchorMs;
    mutable unsigned long webWaitAnchorIntervalMs;
    unsigned long lastFailLogMs;
    uint8_t consecutiveFailCount;
    MqttIncomingHandler incomingHandler;
    void* incomingHandlerUserData;

    static void mqttMessageCallback(char* topic, byte* payload, unsigned int length);
    static MqttClientWrapper* callbackInstance;

    /** Reconecta só se backoff permitir (não forçar em cada publish). */
    bool ensureConnected();
    /** true se já conectado — sem tentativa de TCP/MQTT. */
    bool isConnectedCached() const { return mqtt.connected(); }
    bool subscribeInboundTopics();
    bool publishOnlineStatus();
    void bumpReconnectBackoff();
};

#else

class MqttClientWrapper {
public:
    bool begin(const String&) { return false; }
    void loop() {}
    bool isConnected() const { return false; }
    uint16_t webLoadWaitSec() const { return 0; }
    bool publishTelemetry(const MqttTelemetryReading&) { return false; }
    bool publishLevels(const MqttLevelsReading&) { return false; }
    bool publishHeartbeat(const MqttHeartbeatReading&) { return false; }
    bool publishEcOperation(const MqttEcOperationReading&) { return false; }
    bool publishEcDilution(const MqttEcDilutionReading&) { return false; }
    bool publishDose(const MqttDoseReading&) { return false; }
    bool publishPhOperation(const MqttPhOperationReading&) { return false; }
    bool publishPhDose(const MqttPhDoseReading&) { return false; }
    bool publishEcMetric(const MqttEcMetricReading&) { return false; }
    bool publishPhMetric(const MqttPhMetricReading&) { return false; }
    bool publishEcGain(float) { return false; }
    bool publishEcNutrients(const char*) { return false; }
    bool publishPhGain(float, float) { return false; }
    bool publishAutoSwitch(bool, bool, bool, bool) { return false; }
    bool publishHmiLoop(const MqttHmiLoopReading&) { return false; }
    bool publishPhFlow(float, float, int, int, int = -1, int = -1) { return false; }
    bool publishPhMl(bool, float) { return false; }
    bool publishCommandAck(const MqttCommandAckReading&) { return false; }
    bool publishRuleExecuted(const MqttRuleExecutedReading&) { return false; }
    bool publishProcedureFinished(const MqttProcedureFinishedReading&) { return false; }
    bool publishRelayState(const MqttRelayStateReading&) { return false; }
    bool publishHmiRuleSet(const char*, bool) { return false; }
    bool publishHmiRuleDelete(const char*) { return false; }
    bool publishHmiRuleJson(const char*) { return false; }
    void setIncomingHandler(MqttIncomingHandler, void*) {}
};

#endif

#endif
