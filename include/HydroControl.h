#ifndef HYDRO_CONTROL_H
#define HYDRO_CONTROL_H

#include <Arduino.h>
#include <Wire.h>
#include "Config.h"
#if HIDRO_ENABLE_DS18B20_FALLBACK
#include <OneWire.h>
#include <DallasTemperature.h>
#endif
#include <PCF8574.h>
#if USE_PH_MODBUS_SENSOR
#include "Rs485Bus.h"
#include "PhModbusSensor.h"
#else
#include "PHSensor.h"
#endif
#include "EcModbusSensor.h"
#include "DiscreteLevelBank.h"
#include "Controller.h"  // ✅ Controller KP para controle automático de EC
#include "EcDilutionController.h"
#include "WaterFlowSensor.h"
#include "FlowSensorBank.h"
#include "AdaptivePHController.h"
#include <ArduinoJson.h>  // ✅ Para JsonArray en executeWebDosage
#include "PreferencesManager.h"  // ✅ Para persistência em NVS
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

// ===== SISTEMA SEQUENCIAL SIMPLES =====
enum SequentialState {
    IDLE,           // Parado - nenhuma dosagem ativa
    DOSING,         // Pulso ON do nutriente atual
    PULSE_GAP,      // Gap entre pulsos do mesmo nutriente
    WAITING,        // Pausa curta entre nutrientes (~3s) — publicado como "dosing" na UI
    RECIRCULATING   // Aguardando tempo_recirculacao após secuencia completa
};

enum DilutionState {
    DILUTION_IDLE,
    DILUTION_WAIT_DRAIN_ACK,
    DILUTION_DRAINING,
    DILUTION_WAIT_FILL_ACK,
    DILUTION_FILLING,
    DILUTION_RECIRCULATING
};

struct SimpleNutrient {
    String name;        // Nome do nutriente (ex: "Grow", "Micro")
    int relay;          // Índice do relé (0-15 para ESP-HIDROWAVE)
    float dosageML;     // Quantidade em ml
    int durationMs;     // Duração total estimada (legado / telemetria)
    float flowRateMlPerS; // Caudal da bomba deste nutriente
};

/** Evento emitido ao completar dosagem de um nutriente (para Supabase nutrient_dosages). */
struct NutrientDoseEvent {
    char sequenceId[24];
    char nutrientName[32];
    int relayNumber;
    float dosageMl;
    float dosageTimeSeconds;
    float ecBefore;
    float ecSetpoint;
    const char* source;
};

typedef void (*NutrientDoseCallback)(const NutrientDoseEvent* event, void* userData);
typedef void (*EcOperationSyncCallback)(void* userData);
typedef void (*PhOperationSyncCallback)(void* userData);
typedef void (*PhysicalRecircCallback)(bool starting, const char* domain, void* userData);
/** true = recirculación activa (o no requerida) → Auto EC/pH puede dosificar.
 *  Preferir CirculationMixStatusCallback (0=ok, 1=no tipada, 2=OFF).
 */
typedef bool (*CirculationMixOkCallback)(void* userData);
/** 0=Ok, 1=NotTyped, 2=Inactive — mismo contrato que CirculationMixGate. */
typedef uint8_t (*CirculationMixStatusCallback)(void* userData);

/** Evento emitido ao completar dosagem pH (para Supabase ph_dosages). */
struct PhDoseEvent {
    char sequenceId[24];
    char direction[8];
    int relayNumber;
    float dosageMl;
    float dosageTimeSeconds;
    float phBefore;
    float phSetpoint;
    float kAcid;
    float kBase;
    float errorH;
    const char* source;
};

typedef void (*PhDoseCallback)(const PhDoseEvent* event, void* userData);
typedef void (*PhGainLearnedCallback)(void* userData);
typedef void (*EcGainLearnedCallback)(void* userData);

/** Métricas de ciclo Auto EC (cada checkAutoEC con PV válido). */
struct EcControllerMetricEvent {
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
    char sequenceId[24];
};

/** Métricas de ciclo Auto pH (cada checkAutoPH con PV válido). */
struct PhControllerMetricEvent {
    float phSetpoint;
    float phBefore;
    float errorH;
    char direction[8];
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
    char sequenceId[24];
};

typedef void (*EcMetricCallback)(const EcControllerMetricEvent* event, void* userData);
typedef void (*PhMetricCallback)(const PhControllerMetricEvent* event, void* userData);

/** Evento ao completar diluição EC (dreno + reposição). */
struct EcDilutionEvent {
    char sequenceId[24];
    float ecBefore;
    float ecSetpoint;
    float volumeTargetL;
    float volumeMeasuredL;
    float drainDurationSec;
    float fillDurationSec;
    const char* source;
};

typedef void (*EcDilutionCallback)(const EcDilutionEvent* event, void* userData);
typedef uint32_t (*DilutionSlaveRelayCallback)(const uint8_t* mac, int relayIndex, bool on, void* userData);
typedef bool (*DilutionLinkQuery)(const uint8_t* mac, bool* online, unsigned long* sinceSec, void* userData);
/** Máscara de relés vistos ON. false = todavía no hay foto fiable del esclavo. */
typedef bool (*DilutionOnMaskQuery)(const uint8_t* mac, uint8_t* onMask, void* userData);
typedef void (*DilutionCancelUnsentFn)(const uint8_t* mac, int relay, void* userData);

class HydroControl {
public:
    #ifndef NUM_RELAYS
        #define NUM_RELAYS 16
    #endif
    // La macro NUM_RELAYS se usa para arrays (líneas 110-112)
    // Para acceso como constante estática, usar directamente el valor o la macro
    static constexpr int NUM_RELAYS_VALUE = 16;  // Valor debe coincidir con NUM_RELAYS
    
    HydroControl();
    bool begin();
    void loop();
    void update();
    void showMessage(String msg);
    bool toggleRelay(int relay, int seconds = 0);
    bool setRelay(int relay, bool state, int seconds = 0);
    bool isPcf1Ok() const { return pcf1_ok; }
    bool isPcf2Ok() const { return pcf2_ok; }
    void updateSensorData(float temp, float humidity, float ph, float ecUsCm);
    void updateRelayTimers();
    bool* getRelayStates() { return relayStates; }
    bool areSensorsWorking() { return sensorsOk; }
    bool isWaterLevelOk() { return tankLevelOk; }
    /** normal = ≠vazio; carrera = solo alto (4/4); indep = sin nivel. Persistido NVS. */
    enum LevelInterlockMode : uint8_t {
        LEVEL_INTERLOCK_NORMAL = 0,
        LEVEL_INTERLOCK_CARRERA = 1,
        LEVEL_INTERLOCK_INDEP = 2
    };
    bool setLevelInterlockMode(LevelInterlockMode mode);
    LevelInterlockMode getLevelInterlockMode() const { return levelInterlockMode; }
    const char* getLevelInterlockModeName() const;
    /**
     * true si nivel bajo, dilución/P1, o bomba de circulación OFF (si tipada).
     * Pausa Auto EC/pH. No confundir con tempo_recirculacao post-dosis.
     */
    bool isAutoDosingPausedByInterlock() const;
    void setCirculationMixOkCallback(CirculationMixOkCallback cb, void* userData);
    void setCirculationMixStatusCallback(CirculationMixStatusCallback cb, void* userData);
    /** 0=ok, 1=no tipada, 2=OFF; 0 si no hay callback de status/mix. */
    uint8_t getCirculationMixStatus() const;
    /**
     * Gate P1: pausa Auto EC/pH mientras un procedimiento secuencial de tanque está activo.
     * Sin timers — liberar con setTankProcedureActive(false) al terminar el script.
     */
    void setTankProcedureActive(bool active);
    bool isTankProcedureActive() const { return tankProcedureHoldCount > 0; }
    bool isLevelWet(int levelIndex) const;
    const char* getWaterLevelAggregate() const;
    bool isDiscreteLevelBankActive() const { return levelBank.isAvailable(); }
    /** PCF niveles online (I2C). false = no inventar L1–L4. */
    bool isLevelPcfOnline() const { return pcf1_ok && levelBank.isAvailable(); }
    /** true solo con HIDRO_SIMULATE_WATER_LEVELS=1 (compile). Offline ≠ simulated. */
    bool areLevelsCompileSimulated() const {
#if HIDRO_SIMULATE_WATER_LEVELS
        return true;
#else
        return false;
#endif
    }
    uint8_t getLevelPcfAddress() const { return levelPcfAddress; }
    
    // Getters para leituras dos sensores
    float& getTemperature() { return temperature; }
    const float& getTemperature() const { return temperature; }
    float& getpH() { return pH; }
    const float& getpH() const { return pH; }
    /** @deprecated Use getEC() — retorna o mesmo µS/cm (alias para regras legacy "tds"). */
    float& getTDS() { return ec; }
    const float& getTDS() const { return ec; }
    float& getEC() { return ec; }
    const float& getEC() const { return ec; }
    bool isEcValid() const { return ecValid; }
    bool isPhValidForTelemetry() const;
    bool isEcValidForTelemetry() const;
    bool isTempValidForTelemetry() const;
    /** El rescate de radio no cuenta contra los 12 s de frescura. */
    void accountRadioHold();
    /** Δ = lectura ahora − referencia al abrir la ventana de 24 h. */
    bool hasConsumoEc24hDelta() const { return consumoEc24hDeltaValid_; }
    float consumoEc24hDelta() const { return consumoEc24hDelta_; }
    bool hasConsumoPh24hDelta() const { return consumoPh24hDeltaValid_; }
    float consumoPh24hDelta() const { return consumoPh24hDelta_; }
    /** Ventana en curso: referencia (T0) y segundos desde que abrió. */
    bool consumoEc24hOpen() const { return consumoEc24hWindowOpen; }
    float consumoEc24hRef() const { return consumoEc24hT0; }
    uint32_t consumoEc24hElapsedSec() const {
        if (!consumoEc24hWindowOpen) {
            return 0;
        }
        return static_cast<uint32_t>((millis() - consumoEc24hStartMs) / 1000UL);
    }
    bool consumoPh24hOpen() const { return consumoPh24hWindowOpen; }
    float consumoPh24hRef() const { return consumoPh24hT0; }
    uint32_t consumoPh24hElapsedSec() const {
        if (!consumoPh24hWindowOpen) {
            return 0;
        }
        return static_cast<uint32_t>((millis() - consumoPh24hStartMs) / 1000UL);
    }
    /** ms desde última lectura válida; ULONG_MAX si nunca hubo. */
    unsigned long getEcValidAgeMs() const;
    unsigned long getPhValidAgeMs() const;
    unsigned long getTempValidAgeMs() const;
    String getTankStatus();
    float getWaterTemp();
    
    // ✅ Controller KP - Controle automático de EC
    ECController& getECController() { return ecController; }
    const ECController& getECController() const { return ecController; }
    void setECSetpoint(float setpoint, bool saveToNVS = true);  // ✅ saveToNVS: false para evitar guardar múltiples veces
    float getECSetpoint() const { return ecSetpoint; }
    void setECTolerance(float tolerance, bool saveToNVS = true);
    float getECTolerance() const { return ecTolerance; }
    void setAutoECEnabled(bool enabled, bool saveToNVS = true);  // ✅ saveToNVS: false para evitar guardar múltiples veces
    bool isAutoECEnabled() const { return autoECEnabled; }
    /** Último candado. INACTIVO frena Auto EC y Auto pH sin borrar sus interruptores. */
    void setDosingArmed(bool armed);
    bool isDosingArmed() const { return dosingArmed_; }
    void setAutoECInterval(int intervalSeconds, bool saveToNVS = true);
    int getAutoECInterval() const { return autoECIntervalSeconds; }
    void setMaxStepEcFraction(float fraction);
    float getMaxStepEcFraction() const { return ecAggressiveness; }
    void setConsumoEc24hEnabled(bool enabled);
    bool isConsumoEc24hEnabled() const { return consumoEc24hEnabled; }
    void setConsumoPh24hEnabled(bool enabled);
    bool isConsumoPh24hEnabled() const { return consumoPh24hEnabled; }
    void setTempoRecirculacaoSeconds(unsigned long seconds);
    unsigned long getTempoRecirculacaoSeconds() const { return tempoRecirculacaoSeconds; }
    void setEcPulseDosing(float pulseMl, float pulseGapSec, bool saveToNVS = true);
    float getEcPulseMl() const { return ecPulseMl; }
    float getEcPulseGapSec() const { return ecPulseGapSec; }
    void setPhPulseDosing(float pulseMl, float pulseGapSec, bool saveToNVS = true);
    float getPhPulseMl() const { return phPulseMl; }
    float getPhPulseGapSec() const { return phPulseGapSec; }
    void setNutrientDoseCallback(NutrientDoseCallback cb, void* userData);
    void setEcOperationSyncCallback(EcOperationSyncCallback cb, void* userData);
    void setPhysicalRecircCallback(PhysicalRecircCallback cb, void* userData);
    void setEcMetricCallback(EcMetricCallback cb, void* userData);
    void setPhMetricCallback(PhMetricCallback cb, void* userData);

    /** ml reales de la dosis en curso: u(t) × agresividad, ya repartidos en la receta. */
    float activeEcDoseMl() const { return lastSequenceTotalMl; }
    /** ml reales de la dosis pH en curso: ideal × agresividad. */
    float activePhDoseMl() const { return phCycleMlApplied; }
    /** Estado operacional Auto EC para UI (relay_master.ec_operation_*). */
    const char* getEcOperationStateName() const;
    int getEcOperationRemainingSec() const;
    /** Resto do ciclo dose+homogeneização (não diluição). 0 se idle/diluindo. */
    int getEcOperationCycleRemainingSec() const;
    int getEcNextCheckInSec() const;
    float getEcDilutionTargetL() const {
        // Em filling a UI não usa litros como stop — target só faz sentido no dreno.
        if (dilutionState == DILUTION_FILLING || dilutionState == DILUTION_WAIT_FILL_ACK) {
            return 0.0f;
        }
        return dilutionTargetL;
    }
    float getEcDilutionProgressL() const { return dilutionProgressL; }
    bool isDilutionActive() const { return dilutionState != DILUTION_IDLE; }
    bool isDilutionAwaitingValve() const {
        return dilutionState == DILUTION_WAIT_DRAIN_ACK || dilutionState == DILUTION_WAIT_FILL_ACK;
    }
    /** true si este relé es dreno/fill de la dilución en curso (bloquea Manual). */
    bool holdsDilutionValve(bool isLocal, const uint8_t* mac, int relay) const;
    void notifyDilutionRelayAck(uint32_t commandId, bool success, bool actualOn, int relayNumber = -1);
    void notifyDilutionObservedRelay(const uint8_t* mac, int relay, bool state, bool online);
    /** idle|drain|fill|recirc — telemetría [RES]/[FLOW]. */
    const char* getDilutionPhaseName() const {
        switch (dilutionState) {
            case DILUTION_WAIT_DRAIN_ACK:
            case DILUTION_DRAINING: return "drain";
            case DILUTION_WAIT_FILL_ACK:
            case DILUTION_FILLING: return "fill";
            case DILUTION_RECIRCULATING: return "recirc";
            default: return "idle";
        }
    }

    void setDilutionAutoEnabled(bool enabled, bool saveToNVS = true);
    bool isDilutionAutoEnabled() const { return dilutionAutoEnabled; }
    void setDilutionRelays(int drainRelay, int fillRelay);
    void setDilutionSlaveRelays(const String& drainMac, int drainRelay,
                                const String& fillMac, int fillRelay);
    String getDilutionDrainSlaveMac() const { return dilutionDrainSlaveMac; }
    String getDilutionFillSlaveMac() const { return dilutionFillSlaveMac; }
    int getDilutionDrainRelay() const { return dilutionDrainRelay; }
    int getDilutionFillRelay() const { return dilutionFillRelay; }
    /** Hasta 3 relés extra del mismo Atlas. -1 = vacío. */
    void setDilutionMates(const int drainMates[3], const int fillMates[3]);
    const int *getDilutionDrainMates() const { return dilutionDrainExtra; }
    const int *getDilutionFillMates() const { return dilutionFillExtra; }
    void pulseDilutionSide(bool drainSide, bool on);
    /** YFB5 sesión A→B para ScriptRunner (`wait_liters`). */
    void resetFlowSession();
    float getFlowSessionLiters();
    /** Recirc física para opcode `recirc` (scripts de tanque). */
    void setProcedureRecircActive(bool active);
    void setDilutionSlaveRelayCallback(DilutionSlaveRelayCallback cb, void* userData);
    void setDilutionLinkQuery(DilutionLinkQuery cb, void* userData);
    void setDilutionOnMaskQuery(DilutionOnMaskQuery cb, void* userData);
    void setDilutionCancelUnsent(DilutionCancelUnsentFn cb, void* userData);
    void setDilutionMaxVolumeL(float maxL);
    void setDilutionFillFlowLps(float lps);
    void setFlowmeterPulsesPerLiter(float ppl);
    bool startEcDilution(float volumeLiters, const char* source);
    void setEcDilutionCallback(EcDilutionCallback cb, void* userData);
    EcDilutionController& getEcDilutionController() { return ecDilutionController; }

    // ✅ Auto pH adaptativo
    AdaptivePHController& getAdaptivePHController() { return adaptivePhController; }
    const AdaptivePHController& getAdaptivePHController() const { return adaptivePhController; }
    void setPHSetpoint(float setpoint, bool saveToNVS = true);
    float getPHSetpoint() const { return phSetpoint; }
    void setPHTolerance(float tolerance, bool saveToNVS = true);
    float getPHTolerance() const { return phTolerance; }
    void setAutoPHEnabled(bool enabled, bool saveToNVS = true);
    bool isAutoPHEnabled() const { return autoPHEnabled; }
    void setAutoPHInterval(int intervalSeconds, bool saveToNVS = true);
    int getAutoPHInterval() const { return autoPHIntervalSeconds; }
    void setPhPumpConfig(int relayUp, int relayDown, float flowUp, float flowDown,
                         float mlPerUnitAcid, float mlPerUnitBase, bool saveToNVS = true);
    /** ml por punto de pH del vaso. acid=true es pH−. No usa litros del sistema. */
    bool applyPhMlPerUnit(bool acid, float mlPerPh);
    void setPhAdaptiveConfig(float aggressiveness, float gainAlpha);
    float getPhAggressiveness() const { return phAggressiveness; }
    void resetPhLearnedGains();
    void setPhDoseCallback(PhDoseCallback cb, void* userData);
    void setPhGainLearnedCallback(PhGainLearnedCallback cb, void* userData);
    void setEcGainLearnedCallback(EcGainLearnedCallback cb, void* userData);
    float getPhErrorH() const;
    void setPhRecirculacaoSeconds(unsigned long seconds, bool saveToNVS = true);
    void setPhOperationSyncCallback(PhOperationSyncCallback cb, void* userData);
    const char* getPhOperationStateName() const;
    int getPhOperationRemainingSec() const;
    /** Resto do ciclo dose pH + homogeneização. 0 se idle. */
    int getPhOperationCycleRemainingSec() const;
    int getPhNextCheckInSec() const;
    
    // ✅ TEMPO MORTO (recirculação)
    void setTempoRecirculacao(unsigned long segundos) { tempoRecirculacao = segundos; }
    unsigned long getTempoRecirculacao() const { return tempoRecirculacao; }
    
    // ✅ Persistência pública
    void saveECControllerConfig();  // Salvar configuração do Controller
    void saveNutrientProportions();  // Salvar proporções nutricionais
    
    // ✅ Calibração TDS/EC
    bool calibrateTDS(float standardValue, float measuredValue);  // Calibrar com valores padrão e medido
    bool calibrateTDSWithSolution1413();  // Calibrar automaticamente com solução 1413 µS/cm
    void setTDSCalibrationFactor(float factor);  // Definir fator de calibração manualmente
    void setTDSVRef(float vref);  // Atualizar tensão de referência
    float getTDSCalibrationFactor() const;  // Obter fator de calibração atual
    float getTDSVRef() const;  // Obter tensão de referência atual
    void saveTDSCalibration();  // Salvar calibração EC no NVS
    bool processEcSerialCommand(const String& command);
    
    // ✅ Sistema Sequencial de Dosagem
    void startSimpleSequentialDosage(float totalML, float ecSetpoint, float ecActual);
    void executeWebDosage(JsonArray distribution, int intervalo);
    bool isDosageActive() const { return (currentState != IDLE); }
    void cancelCurrentDosage();
    /** Emergencia: corta EC y pH ya, sin guardar K, y deja el candado INACTIVO. */
    void emergencyStopMesh();
    bool abortAutoOperationsOnBoot();
    
    // ✅ Proporções Dinâmicas da Tabela Nutricional
    void updateNutrientProportions(JsonArray nutrients);  // Receber do frontend
    void calculateProportionsFromMlPerLiter(JsonArray nutrients);  // Calcular proporções
    /** Vazão calibrada (ml/s) para relé 0..7; 0 se não calibrado. */
    float getFlowRateMlPerSecForRelay(int relay) const;
    /** Calib HMI/UART: grava ml/s por relé (nutriente, ghost ou pH). Retorna 1=EC 2=pH 0=fail. */
    int applyPumpFlowCalib(int relay, float flowMlPerSec);
    /** JSON nutrients[] para PATCH ec_config_view (web parity). */
    bool buildNutrientsJsonForCloud(String& out) const;
    int getRelayPhUp() const { return relayPhUp; }
    int getRelayPhDown() const { return relayPhDown; }
    float getFlowRatePhUp() const { return flowRatePhUp; }
    float getFlowRatePhDown() const { return flowRatePhDown; }
    /** Solo el rol. -1 = sin bomba. No toca el caudal calibrado. */
    void setPhPumpRelays(int relayUp, int relayDown);

private:
    // Hardware
#if HIDRO_ENABLE_DS18B20_FALLBACK
    OneWire oneWire;
    DallasTemperature sensors;
#endif
    PCF8574 pcf1, pcf2;
#if USE_PH_MODBUS_SENSOR
    Rs485Bus* rs485Bus;
    PhModbusSensor* phModbusSensor;
#else
    phSensor* pHSensor;
#endif
    EcModbusSensor* ecSensor;
    DiscreteLevelBank levelBank;
    
    // Status dos PCF8574
    bool pcf1_ok;
    bool pcf2_ok;
    uint8_t levelPcfAddress;  // addr real del PCF niveles (scan; excluye 0x24 relés)
    unsigned long lastLevelPcfRetryMs;
    bool writeLocalPumpPin(int relay, bool logicalOn);

    /** Scan 0x20–0x27 / 0x38–0x3F (salta ADDR_2 relés). Paridad 4level_sensors. */
    bool discoverAndBindLevelPcf();
    bool tryBindLevelPcf(uint8_t address);
    void maybeRetryLevelPcf();
    /** Poll L1-L4 cada LEVEL_POLL_MS (antes de Modbus/EC). */
    void pollDiscreteLevels();
    void refreshTankLevelOkFromAggregate();
    void loadLevelInterlockModeFromNVS();
    
    // Status dos sensores
    bool sensorsOk;
    bool tankLevelOk;
    LevelInterlockMode levelInterlockMode;
    
    // Leituras dos sensores
    float temperature;
    float pH;
    float tds;
    float ec;
    bool ecValid;
    bool phValid;
    bool tempValid;
    unsigned long lastPhValidMs;
    unsigned long lastEcValidMs;
    unsigned long lastTempValidMs;
    bool radioHold_;
    unsigned long radioHoldStartMs_;
    
    // Estado dos relés
    bool relayStates[NUM_RELAYS];
    unsigned long startTimes[NUM_RELAYS];
    int timerSeconds[NUM_RELAYS];
    
    // ✅ Controller KP e controle automático de EC
    ECController ecController;
    EcDilutionController ecDilutionController;
    FlowSensorBank flowSensorBank;
    WaterFlowSensor* waterFlowSensor;  // alias slot dilución (bank)
    float ecSetpoint;
    float ecTolerance;
    bool autoECEnabled;
    bool dosingArmed_ = false;
    /** Desactivar Auto EC: terminar secuencia proporcional + recirc antes de parar. */
    bool autoECGracefulStopPending;
    unsigned long lastECCheck;
    static const unsigned long EC_CHECK_INTERVAL = 30000; // 30 segundos
    static const unsigned long CONSUMO_24H_MS = 24UL * 60UL * 60UL * 1000UL;
    int autoECIntervalSeconds;
    unsigned long tempoRecirculacaoSeconds;
    float ecAggressiveness;
    float ecPulseMl;
    float ecPulseGapSec;
    float pulseRemainingMl;
    float pulseChunkMl;
    unsigned long pulseOnDurationMs;
    int pulseIndex;
    bool consumoEc24hEnabled;
    bool consumoEc24hWindowOpen;
    float consumoEc24hT0;
    unsigned long consumoEc24hStartMs;
    bool consumoEc24hHungerPending;
    bool consumoEc24hDilutePending;
    float consumoEc24hDelta_;
    bool consumoEc24hDeltaValid_;
    unsigned long lastECCheckAtMs;
    float ecAtLastSequenceStart;
    float ecSetpointAtLastSequence;
    float lastSequenceTotalMl;
    bool ecGainLearnPending;
    String currentSequenceId;
    const char* currentDoseSource;
    NutrientDoseCallback nutrientDoseCallback;
    void* nutrientDoseCallbackUserData;
    EcOperationSyncCallback ecOperationSyncCallback;
    void* ecOperationSyncCallbackUserData;
    PhysicalRecircCallback physicalRecircCallback;
    void* physicalRecircCallbackUserData;
    CirculationMixOkCallback circulationMixOkCallback;
    void* circulationMixOkCallbackUserData;
    CirculationMixStatusCallback circulationMixStatusCallback;
    void* circulationMixStatusCallbackUserData;

    // ✅ Auto pH adaptativo
    AdaptivePHController adaptivePhController;
    float phSetpoint;
    float phTolerance;
    bool autoPHEnabled;
    unsigned long lastPHCheck;
    unsigned long lastPHCheckAtMs;
    int autoPHIntervalSeconds;
    int relayPhUp;
    int relayPhDown;
    float flowRatePhUp;
    float flowRatePhDown;
    float mlPerPhUnitAcid;
    float mlPerPhUnitBase;
    float phAggressiveness;
    float phPulseMl;
    float phPulseGapSec;
    float phPulseRemainingMl;
    float phPulseChunkMl;
    unsigned long phPulseOnDurationMs;
    int phPulseIndex;
    float phGainAlpha;
    int phConsecutiveCorrections;
    unsigned long phRecircSeconds;
    bool consumoPh24hEnabled;
    bool consumoPh24hWindowOpen;
    float consumoPh24hT0;
    unsigned long consumoPh24hStartMs;
    bool consumoPh24hForcePending;
    float consumoPh24hDelta_;
    bool consumoPh24hDeltaValid_;
    enum PhAutoState { PH_IDLE, PH_DOSING, PH_PULSE_GAP, PH_RECIRCULATING };
    PhAutoState phAutoState;
    unsigned long phStateStartMs;
    int phActiveRelay;
    PhCorrectionPath phActivePath;
    float phCycleHBefore;
    float phCyclePhBefore;
    float phCycleMlApplied;
    float phCycleDurationSec;
    unsigned long phCycleDurationMs;
    String phCurrentSequenceId;
    PhOperationSyncCallback phOperationSyncCallback;
    void* phOperationSyncCallbackUserData;
    PhDoseCallback phDoseCallback;
    void* phDoseCallbackUserData;
    EcMetricCallback ecMetricCallback;
    void* ecMetricCallbackUserData;
    PhMetricCallback phMetricCallback;
    void* phMetricCallbackUserData;
    PhGainLearnedCallback phGainLearnedCallback;
    void* phGainLearnedCallbackUserData;
    EcGainLearnedCallback ecGainLearnedCallback;
    void* ecGainLearnedCallbackUserData;

    // Diluição EC modo A
    DilutionState dilutionState;
    bool dilutionAutoEnabled;
    int dilutionDrainRelay;
    int dilutionFillRelay;
    int dilutionDrainExtra[3];
    int dilutionFillExtra[3];
    String dilutionDrainSlaveMac;
    String dilutionFillSlaveMac;
    float dilutionMaxVolumeL;
    float dilutionFillFlowLps;
    float dilutionTargetL;
    float dilutionProgressL;
    float dilutionDrainMeasuredL;
    float dilutionProgressPublishedL;  // último progress enviado a telemetría
    unsigned long dilutionStateStartMs;
    unsigned long dilutionDrainStartMs;
    unsigned long dilutionFillStartMs;
    unsigned long dilutionFillDurationMs;
    unsigned long dilutionLastPulseMs;
    uint32_t dilutionLastPulseCount;
    String dilutionSequenceId;
    const char* dilutionSource;
    float dilutionEcBefore;
    EcDilutionCallback ecDilutionCallback;
    void* ecDilutionCallbackUserData;
    DilutionSlaveRelayCallback dilutionSlaveRelayCallback;
    void* dilutionSlaveRelayCallbackUserData;
    DilutionLinkQuery dilutionLinkQuery;
    void* dilutionLinkQueryUserData;
    DilutionOnMaskQuery dilutionOnMaskQuery;
    void* dilutionOnMaskQueryUserData;
    DilutionCancelUnsentFn dilutionCancelUnsent;
    void* dilutionCancelUnsentUserData;
    uint8_t dilutionReleaseDrain;
    uint8_t dilutionReleaseFill;
    bool dilutionStraySweepPending;
    unsigned long dilutionReleaseAttemptMs;
    unsigned long dilutionLinkLostSinceMs;
    unsigned long dilutionLinkLogMs;
    int dilutionLastAckRelay;
    bool dilutionLastAckOn;
    unsigned long dilutionLastAckMs;
    volatile uint32_t dilutionPendingCommandId;
    volatile int8_t dilutionAckResult;  // 0=wait, 1=ok, -1=fail
    volatile int dilutionPendingRelay;
    volatile bool dilutionPendingExpectOn;
    unsigned long dilutionAckDeadlineMs;
    
    // ✅ TEMPO MORTO (recirculação) - Aguardar após dosagem antes de medir EC novamente
    unsigned long lastDosageCompleteTime;  // Timestamp da última dosagem completa
    int tankProcedureHoldCount;  // P1: nº de procedimientos tanque activos (sin timer)
    unsigned long tempoRecirculacao;       // Tempo de espera em SEGUNDOS
    
    // ✅ Sistema Sequencial de Dosagem (variáveis privadas)
    SequentialState currentState;
    SimpleNutrient nutrients[8];  // Máximo 8 nutrientes (ajustado para 16 relés)
    int totalNutrients;
    int currentNutrientIndex;
    unsigned long stateStartTime;
    int intervalSeconds;
    
    // ✅ TASK DEDICADA para timing preciso de dosagem
    TaskHandle_t dosingTaskHandle;
    SemaphoreHandle_t dosingMutex;
    volatile bool dosingTaskRunning;
    static void dosingTaskFunction(void* parameter);
    void processDosingTask();  // Função interna da task
    
    // ✅ Proporções Dinâmicas da Tabela Nutricional
    struct NutrientProportion {
        String name;
        int relay;      // Índice do relé (0-15)
        float mlPerLiter;  // ml/L do nutriente
        float flowRate;    // Vazão desta bomba (ml/s); 0 = não calibrada
        float proportion;  // Proporção calculada (0.0 - 1.0)
        bool active;   // Se está ativo
    };
    NutrientProportion dynamicProportions[16];  // Máximo 16 nutrientes (um por relé)
    int activeNutrientsCount;
    float totalMlPerLiter;  // Soma total de mlPerLiter
    /** Caudal manual por bomba R1-R6 (relé 0-5) sem nutriente activo. ml/s */
    float pumpFlowGhostMlPerSec[6];
    char pumpNameGhost_[6][32];
    
    void loadPumpFlowGhosts();
    void savePumpFlowGhost(int relay);
    void parkPumpLeftRecipe(int relay, const char* name, float flowMlPerSec);
    void savePhFlowRatesToNVS();
    
    // Funções internas
    void updateSensors();
    void checkRelayTimers();
    void checkAutoEC();
    void checkAutoPH();  // ✅ Verificar e ajustar pH automaticamente
    void tickConsumoEcWindow();
    void tickConsumoPhWindow();
    void processPhAutoState();
    void processSimpleSequential();  // ✅ Máquina de estados para dosagem sequencial
    void beginEcNutrientPulses();
    bool startEcPulseOn();
    void advanceAfterEcNutrientComplete(unsigned long now);
    /** Plan congelado de la dosis en curso. Se borra al volver a IDLE. */
    struct EcDoseLedger {
        uint8_t magic;
        uint8_t version;
        uint8_t open;
        uint8_t count;
        uint8_t phase;
        uint8_t relay[8];
        float plannedMl[8];
        float deliveredMl[8];
    };
    EcDoseLedger ecDoseLedger_;
    bool ecDoseLedgerOpen_;
    void openEcDoseLedger();
    void persistEcDoseLedger();
    void clearEcDoseLedger();
    void noteEcPulseDelivered(float chunkMl);
    void markEcDoseRecircPhase();
    bool resumeInterruptedEcDose();
    String nutrientNameForRelay(int relay) const;
    /** Una bomba. Se borra al cerrar la recirculación de pH. */
    struct PhDoseLedger {
        uint8_t magic;
        uint8_t version;
        uint8_t open;
        uint8_t phase;
        int8_t relay;
        int8_t path;
        float plannedMl;
        float deliveredMl;
    };
    PhDoseLedger phDoseLedger_;
    bool phDoseLedgerOpen_;
    bool phDoseSkipLearn_;
    void openPhDoseLedger();
    void persistPhDoseLedger();
    void clearPhDoseLedger();
    void notePhPulseDelivered(float chunkMl);
    void markPhDoseRecircPhase();
    bool resumeInterruptedPhDose();
    bool isAutoEcCycleActive() const;
    void completeAutoEcGracefulStopIfNeeded();
    void beginPhDosePulses(float flowMlPerS);
    bool startPhPulseOn(float flowMlPerS);
    void processDilution();
    uint32_t setDilutionRelay(int relayIndex, bool on);
    bool dilutionRadioBlocked() const;
    uint8_t dilutionSideMask(bool drainSide) const;
    void noteDilutionSetup(uint8_t previousDrain, uint8_t previousFill);
    void serviceDilutionRelayRelease(bool force);
    uint32_t commandDilutionSlave(const String& mac, int relay, bool on);
    void cancelUnsentDilution(const String& mac, int relay);
    void reassertDilutionPhaseOutputs(uint8_t previousDrain, uint8_t previousFill);
    void rememberDilutionClaim();
    void beginDilutionValveWait(uint32_t commandId, int relay, bool expectOn);
    void clearDilutionValveWait();
    void confirmDilutionValveAck();
    bool processDilutionValveWait(unsigned long now);
    void logDilutionLink(unsigned long now);
    bool dilutionLinkMute(unsigned long now);
    void noteDilutionAck(int relay, bool on);
    bool dilutionUsesSlaveDrain() const { return dilutionDrainSlaveMac.length() > 0; }
    bool dilutionUsesSlaveFill() const { return dilutionFillSlaveMac.length() > 0; }
    bool dilutionMacMatches(const uint8_t* mac, const String& configured) const;
    void finishDilutionDrainPhase();
    void finishDilutionSequence(bool success);
    void emitEcDilutionEvent();
    bool isTankHighCapacitive() const;
    void applyFlowCalibrationFromPpl(float ppl);
    void emitNutrientDoseEvent(const SimpleNutrient& nutrient);
    void notifyEcOperationChanged();
    void notifyPhOperationChanged();
    void notifyPhysicalRecirc(bool starting, const char* domain);
    void startPhAutoDosage(int relay, float durationSec, PhCorrectionPath path,
                           float mlApplied, float hBefore, float phBefore);
    void finishPhRecirculation();
    void emitPhDoseEvent();
    void learnEcGainAfterSequence();
    void emitEcControllerMetric(bool adjustmentNeeded, bool adjustmentApplied,
                                float dosageMl, float dosageTimeSec, float ecError,
                                const String& sequenceId);
    void emitPhControllerMetric(bool adjustmentNeeded, bool adjustmentApplied,
                                PhCorrectionPath path, const PhDosePlan* plan,
                                const String& sequenceId);
    int computeEcOperationRemainingSec() const;
    int computeEcOperationCycleRemainingSec() const;
    int computePhOperationRemainingSec() const;
    int computePhOperationCycleRemainingSec() const;
    
    // ✅ Persistência em NVS (privadas - carregamento automático)
    void loadECControllerConfig();  // Carregar configuração do Controller ao iniciar
    void loadPHControllerConfig();  // Carregar SP/auto/interval pH do NVS ao iniciar
    void loadNutrientProportions();  // Carregar proporções nutricionais ao iniciar
    float nutrientFlowRateMlPerSec(int idx) const;  // Vazão da bomba (0 = sem calibragem)
    void loadEcCalibrationFromNVS();
    void saveEcCalibrationToNVS();
};

#endif