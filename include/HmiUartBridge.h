#ifndef HMI_UART_BRIDGE_H
#define HMI_UART_BRIDGE_H

#include <Arduino.h>
#include <ArduinoJson.h>
#include "Config.h"

#if ENABLE_HMI_UART

class HydroControl;
class RelayCoordinator;
class MasterSlaveManager;
class SupabaseClient;
class DecisionEngine;
class MqttClientWrapper;

class HmiUartBridge {
public:
    struct Context {
        HydroControl* hydro = nullptr;
        RelayCoordinator* coordinator = nullptr;
        MasterSlaveManager* masterManager = nullptr;
        SupabaseClient* supabase = nullptr;
        DecisionEngine* decisionEngine = nullptr;
        MqttClientWrapper* mqtt = nullptr;
        bool (*cloudOkFn)() = nullptr;
        String (*deviceIdFn)() = nullptr;
        /** Activa o desactiva una regla del DecisionEngine y avisa a la web. */
        bool (*applyRuleSetFn)(const char* ruleId, bool enabled) = nullptr;
        /** Borra una regla del DecisionEngine y avisa a la web. */
        bool (*applyRuleDeleteFn)(const char* ruleId) = nullptr;
        /** Crea una regla corta (nombre, relé Atlas, nivel) y avisa a la web. */
        /** id vacío crea una regla nueva. Con id, actualiza esa regla. */
        bool (*applyRuleCreateFn)(const char* name, const char* mac, int relay,
                                  const char* until, int relay2, const char* until2,
                                  const char* id, const int* extra, uint8_t extraN,
                                  const int* extra2, uint8_t extra2N,
                                  bool whileOn, bool arriveOn,
                                  const uint8_t* extraWhile, const uint8_t* extraArrive,
                                  bool whileOn2, bool arriveOn2,
                                  const uint8_t* extraWhile2, const uint8_t* extraArrive2) = nullptr;
        /** Guarda el nombre Atlas en el catálogo y lo publica a la web. */
        bool (*applyRelayRenameFn)(const char* mac, int relay, const char* name) = nullptr;
        /** Tipagem bomba recirculação (igual web: NVS + fn_recirculacao_continua). */
        bool (*applyCircBindFn)(const char* mac, int relay) = nullptr;
    };

    void attach(const Context& ctx);
    /** Solo el puntero MSM. No reabre UART ni pisa hydro/coordinator. */
    void bindMasterManager(MasterSlaveManager* masterManager);
    void begin();
    void end();
    void loop();
    void maybePublishTelemetry(unsigned long nowMs);
    void dumpLinkStatus(Stream& out) const;
    /** Careo auditoría: último telemetry TX + EC/pH/temp internos. */
    void dumpLastTelemetry(Stream& out) const;
    bool isReady() const { return ready_; }
    static HmiUartBridge* activeInstance();
    /** ml/L y ml/min de cada bomba, los mismos que sube a la web. */
    void publishPlantCfg();
    /** Config de malla aplicada desde la web. La HMI la pinta y no la reenvía. */
    void publishLoopCfg();
    /**
     * Snapshot total_ml (paridad web pump_quantity).
     * MQTT pumps[].relay 0..5 → UART pumps[].relay 1..6 (paridad plant_cfg).
     */
    void publishPumpQty(const char* mqttJson, size_t length);
    /** Un bit confirmado por RELAY-ACK o por cambio de fase. No reconstruye t:slaves. */
    void notifyRelayState(const uint8_t mac[6], int relay, bool on, bool hasTimer = false,
                          int remainingTime = 0);
    /** Empuja el catálogo de nombres de relé al HMI. */
    void pushRelayCatalog();
    /** Empuja lista de reglas (fn_* primero) al HMI. */
    void sendRulesList();

private:
    static const size_t kJsonCapacity = 1536;
    static const size_t kTelemetryJsonCapacity = 768;
    static const size_t kLastTelemetryMax = 768;

    static HmiUartBridge* s_active_;

    Context ctx_;
    bool ready_ = false;
    bool plantCfgPushed_ = false;
    unsigned long lastTelemetryMs_ = 0;
    uint32_t commandId_ = 0;
    char lineBuf_[1536];
    size_t lineLen_ = 0;
    char lastTelemetryJson_[kLastTelemetryMax];
    bool lastTelemetryValid_ = false;
    bool pendingRestart_ = false;
    unsigned long pendingRestartAtMs_ = 0;

    void emitJson(const JsonDocument& doc);
    void sendCmdAck(const char* action, bool ok);
    void sendSysInfo();
    void sendSlavesList();
    void publishTelemetryNow();
    /**
     * Cloud/web: auto_enabled efectivo = dosingArmed && preferencia.
     * No borra interruptores locales; solo alinea ec/ph_config_view.
     */
    void publishEffectiveAutoSwitch();
    /** SoftAP / sin HydroControl: heartbeat vacío para mantener MasterLink. */
    void publishConfigHeartbeat();

    bool handleCommand(JsonDocument& doc);
    bool handleDose(JsonDocument& doc, const char* action);
    bool handleNutrientProportions(JsonDocument& doc);
    bool handleLoopControl(JsonDocument& doc);
    bool handleSetpoint(JsonDocument& doc);
    bool handleRelayLocal(JsonDocument& doc);
    bool handleRelaySlave(JsonDocument& doc);
    bool handleCalib(JsonDocument& doc);
    bool handleWifiConfig(JsonDocument& doc);
    bool handlePumpFlowCalib(JsonDocument& doc);
    bool handlePhDeltaGain(JsonDocument& doc);
    bool handleMasterReboot();
    bool handleFactoryReset();
    bool handleRuleState(JsonDocument& doc);
    bool handleRuleSet(JsonDocument& doc);
    bool handleRuleDelete(JsonDocument& doc);
    bool handleRuleCreate(JsonDocument& doc);
    bool handleRelayRename(JsonDocument& doc);
    bool handleCircBind(JsonDocument& doc);
    void syncPumpFlowToCloud(int target);
    void scheduleRestart(unsigned long delayMs);
    /** true si MAC+relay está lastreado a regra enabled o ciclo Auto. */
    bool isSlaveRelayAutomationLocked(const char* macStr, int relay,
                                      char* reasonOut, size_t reasonLen,
                                      char* labelOut, size_t labelLen) const;

    static int parseRelayChannel(const char* channel);
    static bool parseMacString(const char* macStr, uint8_t macOut[6]);
    static void applyRecipeGain(HydroControl& hydro, float baseDose, float totalMl);
    static bool applyDeadbandFromLimits(HydroControl& hydro, float lo, float hi, bool isEc);
};

#endif // ENABLE_HMI_UART

#endif // HMI_UART_BRIDGE_H
