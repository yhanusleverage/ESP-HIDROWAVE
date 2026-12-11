#include "HydroControl.h"
#include "EspNowChannelPolicy.h"
#include "ESPNowController.h"
#include "PreferencesManager.h"  // ✅ Para persistência em NVS
#include "StatePersistenceManager.h"
#include "SensorSanitize.h"
#include <Preferences.h>
#include <cmath>
#include <climits>
#include <cstring>

static void parseDilutionMateCsv(const String& csv, int* dst);
static bool parseDilutionMac(const String& mac, uint8_t out[6]);

HydroControl::HydroControl()
    : pcf1(0x20)  // Primeiro PCF8574
    , pcf2(0x24)  // Segundo PCF8574
#if HIDRO_ENABLE_DS18B20_FALLBACK
    , oneWire(TEMP_PIN)
    , sensors(&oneWire)
#endif
    , pcf1_ok(false)
    , pcf2_ok(false)
    , levelPcfAddress(PCF8574_ADDR_1)
    , lastLevelPcfRetryMs(0)
    , tankLevelOk(false)
    , levelInterlockMode(LEVEL_INTERLOCK_NORMAL)
    , circulationMixOkCallback(nullptr)
    , circulationMixOkCallbackUserData(nullptr)
    , circulationMixStatusCallback(nullptr)
    , circulationMixStatusCallbackUserData(nullptr)
    , ecController()  // ✅ Inicializar Controller KP
{
    // Inicializa os estados dos relés
    for(int i = 0; i < NUM_RELAYS; i++) {
        relayStates[i] = false;
        startTimes[i] = 0;
        timerSeconds[i] = 0;
    }
#if HIDRO_SIMULATE_WATER_LEVELS
    tankLevelOk = true;
#endif
    
    // ✅ Inicializar controle automático de EC
    ecSetpoint = 0.0;
    ecTolerance = 50.0f;
    autoECEnabled = false;
    dosingArmed_ = false;
    autoECGracefulStopPending = false;
    lastECCheck = 0;
    lastECCheckAtMs = 0;
    autoECIntervalSeconds = 30;  // Padrão: 30 segundos
    tempoRecirculacaoSeconds = 60;
    ecAggressiveness = 0.5f;
    ecPulseMl = 2.0f;
    ecPulseGapSec = 2.0f;
    pulseRemainingMl = 0.0f;
    pulseChunkMl = 0.0f;
    pulseOnDurationMs = 0;
    pulseIndex = 0;
    memset(&ecDoseLedger_, 0, sizeof(ecDoseLedger_));
    ecDoseLedgerOpen_ = false;
    consumoEc24hEnabled = false;
    consumoEc24hWindowOpen = false;
    consumoEc24hT0 = 0.0f;
    consumoEc24hStartMs = 0;
    consumoEc24hHungerPending = false;
    consumoEc24hDilutePending = false;
    consumoEc24hDelta_ = NAN;
    consumoEc24hDeltaValid_ = false;
    ecAtLastSequenceStart = 0.0f;
    ecSetpointAtLastSequence = 0.0f;
    lastSequenceTotalMl = 0.0f;
    ecGainLearnPending = false;
    currentDoseSource = "auto_ec";
    nutrientDoseCallback = nullptr;
    nutrientDoseCallbackUserData = nullptr;
    ecOperationSyncCallback = nullptr;
    ecOperationSyncCallbackUserData = nullptr;
    physicalRecircCallback = nullptr;
    physicalRecircCallbackUserData = nullptr;
    ecMetricCallback = nullptr;
    ecMetricCallbackUserData = nullptr;

    phSetpoint = 6.0f;
    phTolerance = 0.2f;
    autoPHEnabled = false;
    lastPHCheck = 0;
    lastPHCheckAtMs = 0;
    autoPHIntervalSeconds = 300;
    relayPhUp = 1;
    relayPhDown = 0;
    // 0 = bomba sem calibração de vazão (Auto pH não dosa, igual ao Auto EC)
    flowRatePhUp = 0.0f;
    flowRatePhDown = 0.0f;
    mlPerPhUnitAcid = 2.0f;
    mlPerPhUnitBase = 2.0f;
    phAggressiveness = 0.5f;
    phPulseMl = 2.0f;
    phPulseGapSec = 2.0f;
    phPulseRemainingMl = 0.0f;
    phPulseChunkMl = 0.0f;
    memset(&phDoseLedger_, 0, sizeof(phDoseLedger_));
    phDoseLedgerOpen_ = false;
    phDoseSkipLearn_ = false;
    phPulseOnDurationMs = 0;
    phPulseIndex = 0;
    phGainAlpha = 0.2f;
    phConsecutiveCorrections = 0;
    phRecircSeconds = 60;
    consumoPh24hEnabled = false;
    consumoPh24hWindowOpen = false;
    consumoPh24hT0 = 0.0f;
    consumoPh24hStartMs = 0;
    consumoPh24hForcePending = false;
    consumoPh24hDelta_ = NAN;
    consumoPh24hDeltaValid_ = false;
    phAutoState = PH_IDLE;
    phStateStartMs = 0;
    phActiveRelay = -1;
    phActivePath = PH_PATH_NONE;
    phCycleHBefore = 0.0f;
    phCyclePhBefore = 0.0f;
    phCycleMlApplied = 0.0f;
    phCycleDurationSec = 0.0f;
    phCycleDurationMs = 0;
    phOperationSyncCallback = nullptr;
    phOperationSyncCallbackUserData = nullptr;
    phDoseCallback = nullptr;
    phDoseCallbackUserData = nullptr;
    phMetricCallback = nullptr;
    phMetricCallbackUserData = nullptr;
    phGainLearnedCallback = nullptr;
    phGainLearnedCallbackUserData = nullptr;
    ecGainLearnedCallback = nullptr;
    ecGainLearnedCallbackUserData = nullptr;
    tankProcedureHoldCount = 0;
#if USE_PH_MODBUS_SENSOR
    phModbusSensor = nullptr;
#else
    pHSensor = nullptr;
#endif
    ecSensor = nullptr;
    temperature = NAN;
    pH = NAN;
    tds = NAN;
    ec = NAN;
    ecValid = false;
    phValid = false;
    tempValid = false;
    lastPhValidMs = 0;
    lastEcValidMs = 0;
    lastTempValidMs = 0;
    radioHold_ = false;
    radioHoldStartMs_ = 0;
    
    // ✅ Inicializar sistema sequencial de dosagem
    currentState = IDLE;
    totalNutrients = 0;
    currentNutrientIndex = 0;
    stateStartTime = 0;
    intervalSeconds = 3;  // Padrão: 3 segundos entre nutrientes
    
    // ✅ Inicializar proporções dinâmicas
    activeNutrientsCount = 0;
    totalMlPerLiter = 0.0;
    for (int i = 0; i < 6; i++) {
        pumpFlowGhostMlPerSec[i] = 0.0f;
        pumpNameGhost_[i][0] = '\0';
    }
    for (int i = 0; i < 16; i++) {
        dynamicProportions[i].name = "";
        dynamicProportions[i].relay = i;
        dynamicProportions[i].mlPerLiter = 0.0;
        dynamicProportions[i].flowRate = 0.0;
        dynamicProportions[i].proportion = 0.0;
        dynamicProportions[i].active = false;
    }

    waterFlowSensor = nullptr;
    dilutionState = DILUTION_IDLE;
    dilutionAutoEnabled = true;
    dilutionDrainRelay = DILUTION_DRAIN_RELAY_DEFAULT;
    dilutionFillRelay = DILUTION_FILL_RELAY_DEFAULT;
    for (int i = 0; i < 3; ++i) {
        dilutionDrainExtra[i] = -1;
        dilutionFillExtra[i] = -1;
    }
    dilutionMaxVolumeL = DILUTION_MAX_VOLUME_L_DEFAULT;
    dilutionFillFlowLps = DILUTION_FILL_FLOW_LPS;
    dilutionTargetL = 0.0f;
    dilutionProgressL = 0.0f;
    dilutionDrainMeasuredL = 0.0f;
    dilutionProgressPublishedL = -1.0f;
    dilutionStateStartMs = 0;
    dilutionDrainStartMs = 0;
    dilutionFillStartMs = 0;
    dilutionFillDurationMs = 0;
    dilutionLastPulseMs = 0;
    dilutionLastPulseCount = 0;
    dilutionSource = "manual";
    dilutionEcBefore = NAN;
    ecDilutionCallback = nullptr;
    ecDilutionCallbackUserData = nullptr;
    dilutionSlaveRelayCallback = nullptr;
    dilutionSlaveRelayCallbackUserData = nullptr;
    dilutionLinkQuery = nullptr;
    dilutionLinkQueryUserData = nullptr;
    dilutionOnMaskQuery = nullptr;
    dilutionOnMaskQueryUserData = nullptr;
    dilutionCancelUnsent = nullptr;
    dilutionCancelUnsentUserData = nullptr;
    dilutionReleaseDrain = 0;
    dilutionReleaseFill = 0;
    dilutionStraySweepPending = false;
    dilutionReleaseAttemptMs = 0;
    dilutionLinkLostSinceMs = 0;
    dilutionLinkLogMs = 0;
    dilutionLastAckRelay = -1;
    dilutionLastAckOn = false;
    dilutionLastAckMs = 0;
    dilutionPendingCommandId = 0;
    dilutionAckResult = 0;
    dilutionPendingRelay = -1;
    dilutionPendingExpectOn = false;
    dilutionAckDeadlineMs = 0;
}

/**
 * @brief Inicializa o HydroControl e todos os seus componentes
 * 
 * ⚠️ ORDEM PROCEDURAL CRÍTICA (NÃO PODE SER ALTERADA):
 * 
 * 1. Wire.begin() - OBRIGATÓRIO PRIMEIRO (inicializa barramento I2C)
 * 2. Escanear dispositivos I2C (debug)
 * 3. DS18/OneWire — OFF permanente (HIDRO_ENABLE_DS18B20_FALLBACK=0); GPIO4 = YF-B5
 * 4. Temp agua producción = Modbus pH reg0
 * 5. pHSensor / PhModbusSensor
 * 6. ecSensor = new EcAnalogSensor() - Sensor EC analógico
 * 7. DiscreteLevelBank — L1-L4 vía PCF I2C (sin XKR GPIO)
 * 8. delay(100) - Estabilizar barramento I2C
 * 9. pcf1.begin(0xFF) - PCF8574 niveles — NUNCA begin(false) (= write 0x00)
 * 10. pcf2.begin(0xFF) - PCF8574 #2 (relés)
 * 
 * ⚠️ DEPENDÊNCIAS CRÍTICAS:
 * - Wire.begin() DEVE ser chamado PRIMEIRO
 * - begin(false) en RobTillaart ≡ puerto a 0 → todo MOJADO en entradas
 * - Se PCF8574 falhar, relés não funcionarão
 * 
 * @return true se inicialização bem-sucedida, false caso contrário
 */
bool HydroControl::begin() {
    // ⚠️ PASSO 1: Inicializar I2C uma única vez - OBRIGATÓRIO PRIMEIRO
    // Por quê: PCF8574 depende do barramento I2C
    // ✅ CORREÇÃO CRÍTICA: Verificar se I2C já está iniciado antes de chamar Wire.begin()
    // Isso evita o erro "Bus already started in Master Mode"
    // ✅ PADRÃO ESP-NOW MASTERTASK: Usar static bool para garantir inicialização única
    static bool i2cInitialized = false;
    
    if (!i2cInitialized) {
        Wire.begin(I2C_SDA, I2C_SCL);
        Wire.setClock(I2C_CLOCK_HZ);
        Wire.setTimeOut(I2C_TIMEOUT_MS);
        i2cInitialized = true;
        Serial.printf("🔌 I2C inicializado SDA=%d SCL=%d @ %u Hz\n",
                      I2C_SDA, I2C_SCL, static_cast<unsigned>(I2C_CLOCK_HZ));
        delay(50); // Pequena pausa para estabilizar
    } else {
        Serial.println("ℹ️ I2C já estava inicializado (reutilizando)");
        Wire.setClock(I2C_CLOCK_HZ);
        Wire.setTimeOut(I2C_TIMEOUT_MS);
    }
    
    Serial.println("🔍 Escaneando dispositivos I2C...");
    
    // Scan I2C antes de inicializar os dispositivos
    for(byte i = 8; i < 120; i++) {
        Wire.beginTransmission(i);
        if (Wire.endTransmission() == 0) {
            Serial.printf("✅ Dispositivo I2C encontrado no endereço 0x%02X\n", i);
        }
    }

    // Inicializar sensores
#if HIDRO_ENABLE_DS18B20_FALLBACK
    oneWire.begin(TEMP_PIN);
    sensors.begin();
    Serial.printf("[TEMP] DS18 OneWire GPIO%d (legacy; no usar con YFB5 en GPIO4)\n", TEMP_PIN);
#else
    Serial.println("[TEMP] DS18/OneWire OFF (permanente) — temp agua = Modbus pH; GPIO4 = YF-B5");
#endif

#if USE_PH_MODBUS_SENSOR
    phModbusSensor = new PhModbusSensor(PH_RS485_RX_PIN,
                                        PH_RS485_TX_PIN,
                                        PH_RS485_DE_RE_PIN,
                                        PH_MODBUS_BAUD,
                                        PH_MODBUS_ADDR,
                                        PH_MODBUS_REG,
                                        PH_MODBUS_SCALE);
    phModbusSensor->begin();
    Serial.println("[pH] Modbus RS485 iniciado (RO=34 DI=26 DE/RE=32)");
#else
    pHSensor = new phSensor();
    pHSensor->calibrate(2.56, 3.3, 2.05, false);
    pinMode(PH_PIN, INPUT);
    ESP32_ADC_CONFIGURE_PIN(PH_PIN);
#endif

    // Inicializar sensor EC
    ESP32_ADC_CONFIGURE_PIN(EC_SENSOR_ANALOG_PIN);
    ecSensor = new EcAnalogSensor(EC_SENSOR_ANALOG_PIN, TDS_VREF, TDS_CALIBRATION_FACTOR);
    ecSensor->begin();
    loadEcCalibrationFromNVS();

    // K = 396/ppl (datasheet). ppl se calibra con volumen real (balde), nunca con EC post-dilución.
    const float nominalPpl = FLOW_PULSES_PER_LITER;
    const float initialCal = (FLOWMETER_PULSES_PER_LITER > 0.0f)
        ? (nominalPpl / FLOWMETER_PULSES_PER_LITER)
        : FLOW_CALIBRATION_FACTOR;
    flowSensorBank.beginDefaultDilution(
        FLOW_SENSOR_PIN, FLOW_HZ_PER_LPM, initialCal, FLOW_WINDOW_MS);
    waterFlowSensor = flowSensorBank.dilutionSensor();
    Serial.printf("[DILUTION] YF-B5 GPIO%d Hz/Lpm=%.1f K=%.3f (FALLING+debounce; litros=pulsos/396*K)\n",
                  FLOW_SENSOR_PIN, FLOW_HZ_PER_LPM, initialCal);

#if !HIDRO_SIMULATE_WATER_LEVELS
    Serial.println("[LEVEL] HIDRO_SIMULATE_WATER_LEVELS=0 — L1-L4 vía PCF8574 (scan I2C; sin XKR GPIO)");
#else
    Serial.println("[LEVEL] HIDRO_SIMULATE_WATER_LEVELS=1 — L1-L4 simulados ON");
#endif
    levelBank.begin();

    // Pequena pausa para estabilizar o barramento I2C
    delay(100);

    // Inicializar PCF8574s com tratamento de erro
    Serial.println("\n╔════════════════════════════════════════════════════╗");
    Serial.println("║   🔧 INICIALIZANDO PCF8574                          ║");
    Serial.println("╚════════════════════════════════════════════════════╝");

#if !HIDRO_SIMULATE_WATER_LEVELS
    // Niveles: descubrir addr (0x20 preferido; excluye 0x24 = relés). Paridad 4level_sensors.
    if (!discoverAndBindLevelPcf()) {
        Serial.println("⚠️ [LEVEL] PCF niveles OFFLINE — no se publicarán L1-L4 reales");
        Serial.println("   Checklist: VCC/GND PCF, SDA21/SCL22, pull-ups, A0-A2≠relés(0x24)");
        Serial.println("   Reintento cada LEVEL_PCF_RETRY_MS (serial: LEVEL offline …)");
    }
#else
    pcf1_ok = false;
#endif
    
    // ✅ PCF2 (0x24) - Relés peristálticos (SAÍDAS) - TODOS os relés (0-7)
    Wire.beginTransmission(PCF8574_ADDR_2);
    bool pcf2Present = (Wire.endTransmission() == 0);
    if (pcf2Present) {
        pcf2_ok = pcf2.begin(0xFF);  // HIGH = relé off; no usar begin(false)
        if (!pcf2_ok) {
            Serial.println("❌ [PCF2] Falha ao inicializar PCF8574 #2 (0x24)");
            Serial.println("   ⚠️ Verifique conexões I2C e endereço");
        } else {
            Serial.println("✅ [PCF2] PCF8574 #2 inicializado (0x24) - Relés peristálticos");
            // Inicializar todos os relés em HIGH (desligados)
            for (int i = 0; i < 8; i++) {
                relayStates[i] = false;
                startTimes[i] = 0;
                timerSeconds[i] = 0;
                pcf2.write(i, HIGH);  // HIGH = relé desligado
            }
            Serial.println("   📤 P0-P7 configurados como SAÍDAS (relés) - Todos DESLIGADOS");
        }
    } else {
        Serial.println("⚠️ [PCF2] PCF8574 #2 (0x24) não detectado no barramento I2C");
        pcf2_ok = false;
    }
    
    Serial.println("✅ [PCF8574] Inicialização completa");
    Serial.printf("[PCF] levels_addr=0x%02X pcf1=%d pcf2=%d sim=%d\n",
                  static_cast<unsigned>(levelPcfAddress),
                  pcf1_ok ? 1 : 0,
                  pcf2_ok ? 1 : 0,
                  areLevelsCompileSimulated() ? 1 : 0);
    Serial.println("╚════════════════════════════════════════════════════╝\n");

    // Resetar estados dos relés
    for (int i = 0; i < NUM_RELAYS; i++) {
        relayStates[i] = false;
        startTimes[i] = 0;
        timerSeconds[i] = 0;
    }

    Serial.println("\n🚀 Sistema iniciado" + 
                  String(!pcf1_ok || !pcf2_ok ? " com avisos" : " sem erros"));
    
    // ✅ Carregar configuração persistida do Controller KP
    loadLevelInterlockModeFromNVS();
    loadECControllerConfig();
    loadNutrientProportions();
    loadPumpFlowGhosts();
    loadPHControllerConfig();
    int32_t armedNvs = 0;
    if (PreferencesManager::loadConfigInt("dosing_armed", armedNvs)) {
        dosingArmed_ = armedNvs != 0;
    }
    Serial.printf("[ARM] candado %s\n", dosingArmed_ ? "ACTIVO" : "INACTIVO");
    adaptivePhController.loadFromNVS();
    if (adaptivePhController.getValidLearningCycles() == 0) {
        adaptivePhController.setSeedFromMlPerPhUnit(phSetpoint, mlPerPhUnitAcid, mlPerPhUnitBase);
    }
    
    // Return true if basic initialization succeeded (even with PCF errors)
    return true;
}

void HydroControl::loop() {
    // Call the existing update method
    update();
}

void HydroControl::update() {
    accountRadioHold();
    pollDiscreteLevels();
    updateSensors();
    flowSensorBank.tickAll();
    waterFlowSensor = flowSensorBank.dilutionSensor();
#if FLOW_SERIAL_DEBUG
    if (waterFlowSensor && dilutionState != DILUTION_IDLE &&
        waterFlowSensor->consumeWindowReady()) {
        Serial.printf(
            "[FLOW] F=%.1f valid=%d lvl=%d pulses=%lu Q=%.2f total=%.3f L rej=%s | dil=%s prog=%.2f/%.2f L\n",
            waterFlowSensor->freqHz(),
            waterFlowSensor->valid() ? 1 : 0,
            waterFlowSensor->pinLevel(),
            static_cast<unsigned long>(waterFlowSensor->lastWindowPulses()),
            waterFlowSensor->flowRateLitersPerMin(),
            waterFlowSensor->totalLiters(),
            waterFlowSensor->rejectReason(),
            getDilutionPhaseName(),
            dilutionProgressL,
            dilutionTargetL);
#if FLOW_DEBUG
        Serial.printf(
            "[FLOW dbg] why=%s raw=%lu deb=%lu dt_min=%lu us dt_max=%lu us\n",
            waterFlowSensor->rejectReason(),
            static_cast<unsigned long>(waterFlowSensor->edgesRaw()),
            static_cast<unsigned long>(waterFlowSensor->debounceRejects()),
            static_cast<unsigned long>(waterFlowSensor->minIntervalUs()),
            static_cast<unsigned long>(waterFlowSensor->maxIntervalUs()));
#endif
    }
#endif
    checkRelayTimers();
    processPhAutoState();
    processDilution();
    checkAutoEC();
    checkAutoPH();
    processSimpleSequential();
}

void HydroControl::pollDiscreteLevels() {
#if HIDRO_SIMULATE_WATER_LEVELS
    tankLevelOk = true;
#else
    static unsigned long lastLevelPollMs = 0;
    static unsigned long lastLevelLogMs = 0;
    static bool levelOfflineLatched = false;
    const unsigned long now = millis();

    maybeRetryLevelPcf();

    if (now - lastLevelPollMs < LEVEL_POLL_MS) {
        return;
    }
    lastLevelPollMs = now;

    if (levelBank.poll(pcf1, pcf1_ok)) {
        refreshTankLevelOkFromAggregate();
        levelOfflineLatched = false;
        if (now - lastLevelLogMs >= LEVEL_LOG_MS) {
            lastLevelLogMs = now;
            // Formato auditable (grep LEVEL / PCF=) — paridad 4level_sensors
            Serial.printf(
                "LEVEL L1=%s L2=%s L3=%s L4=%s → %s | PCF=0x%02X | ilock=%s ok=%d\n",
                levelBank.isWet(1) ? "MOJADO" : "SECO",
                levelBank.isWet(2) ? "MOJADO" : "SECO",
                levelBank.isWet(3) ? "MOJADO" : "SECO",
                levelBank.isWet(4) ? "MOJADO" : "SECO",
                levelBank.getWaterLevel(),
                static_cast<unsigned>(levelPcfAddress),
                getLevelInterlockModeName(),
                tankLevelOk ? 1 : 0);
        }
    } else if (!levelBank.hasSample()) {
        if (levelBank.isBusLost()) {
            pcf1_ok = false;
        }
        if (levelInterlockMode != LEVEL_INTERLOCK_INDEP) {
            tankLevelOk = false;
        }
        static unsigned long lastOfflineBeatMs = 0;
        const bool justOffline = !levelOfflineLatched;
        if (justOffline || (now - lastOfflineBeatMs >= 30000UL)) {
            lastOfflineBeatMs = now;
            levelOfflineLatched = true;
            Serial.printf(
                "LEVEL offline pcf1=%d addr=0x%02X pcf2=%d — sin L1-L4 reales (no XKR) | retry=%lums\n",
                pcf1_ok ? 1 : 0,
                static_cast<unsigned>(levelPcfAddress),
                pcf2_ok ? 1 : 0,
                static_cast<unsigned long>(LEVEL_PCF_RETRY_MS));
        }
    }
#endif
}

bool HydroControl::tryBindLevelPcf(uint8_t address) {
    if (address == PCF8574_ADDR_2) {
        return false;  // 0x24 = relés — nunca niveles
    }
    Wire.beginTransmission(address);
    const uint8_t bus = Wire.endTransmission();
    if (address == PCF8574_ADDR_1 && bus != 0) {
        Serial.printf("[LEVEL] 0x%02X endTransmission=%u\n",
                      static_cast<unsigned>(address),
                      static_cast<unsigned>(bus));
    }
    if (bus != 0) {
        return false;
    }
    if (!pcf1.setAddress(address)) {
        Serial.printf("❌ [LEVEL] setAddress(0x%02X) falló\n", static_cast<unsigned>(address));
        return false;
    }
    // begin(0xFF): entradas HIGH. NUNCA begin(false) → write 0x00 → falso MOJADO.
    if (!pcf1.begin(0xFF)) {
        Serial.printf("❌ [LEVEL] PCF begin(0x%02X) falló\n", static_cast<unsigned>(address));
        return false;
    }
    if (!pcf1.isConnected()) {
        Serial.printf("❌ [LEVEL] PCF 0x%02X ACK pero isConnected=0\n", static_cast<unsigned>(address));
        return false;
    }
    pcf1.write8(0xFF);
    levelPcfAddress = address;
    pcf1_ok = true;
    levelBank.begin();
    Serial.printf("✅ [LEVEL] PCF niveles @ 0x%02X (NPN active-LOW P0-P3)\n",
                  static_cast<unsigned>(address));
    levelBank.dumpRawPins(pcf1);
    return true;
}

bool HydroControl::discoverAndBindLevelPcf() {
    // Preferir 0x20, luego resto PCF8574, luego PCF8574A — excluye 0x24 (relés)
    static const uint8_t order[] = {
        0x20, 0x21, 0x22, 0x23, /* skip 0x24 */ 0x25, 0x26, 0x27,
        0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F
    };
    /* -1 desconocido, 0 fallo, 1 ok. El scan solo se anuncia si el resultado cambia. */
    static int lastScanResult = -1;
    const bool announce = (lastScanResult != 0);
    if (announce) {
        Serial.println("[LEVEL] scan PCF niveles 0x20-0x27 / 0x38-0x3F (skip 0x24 relés)…");
    }
    for (uint8_t i = 0; i < sizeof(order); i++) {
        if (tryBindLevelPcf(order[i])) {
            lastScanResult = 1;
            return true;
        }
    }
    pcf1_ok = false;
    if (!levelBank.hasSample()) {
        levelBank.begin();
    }
    if (announce) {
        Serial.println("✗ [LEVEL] ningún PCF niveles en bus (solo relés 0x24 u offline)");
    }
    lastScanResult = 0;
    return false;
}

void HydroControl::maybeRetryLevelPcf() {
#if HIDRO_SIMULATE_WATER_LEVELS
    return;
#else
    if (pcf1_ok && levelBank.isAvailable()) {
        return;
    }
    const unsigned long now = millis();
    if (now - lastLevelPcfRetryMs < LEVEL_PCF_RETRY_MS) {
        return;
    }
    lastLevelPcfRetryMs = now;
    Wire.setClock(I2C_CLOCK_HZ);
    Wire.setTimeOut(I2C_TIMEOUT_MS);
    if (discoverAndBindLevelPcf()) {
        Serial.println("[LEVEL] PCF niveles recuperado — L1-L4 activos");
    }
#endif
}

void HydroControl::refreshTankLevelOkFromAggregate() {
#if HIDRO_SIMULATE_WATER_LEVELS
    tankLevelOk = true;
    return;
#endif
    if (levelInterlockMode == LEVEL_INTERLOCK_INDEP) {
        tankLevelOk = true;
        return;
    }
    const char* wl = getWaterLevelAggregate();
    if (!wl || !wl[0]) {
        tankLevelOk = false;
        return;
    }
    if (levelInterlockMode == LEVEL_INTERLOCK_CARRERA) {
        tankLevelOk = (strcmp(wl, "alto") == 0);
    } else {
        tankLevelOk = (strcmp(wl, "vazio") != 0);
    }
}

const char* HydroControl::getLevelInterlockModeName() const {
    if (levelInterlockMode == LEVEL_INTERLOCK_CARRERA) {
        return "carrera";
    }
    if (levelInterlockMode == LEVEL_INTERLOCK_INDEP) {
        return "indep";
    }
    return "normal";
}

bool HydroControl::setLevelInterlockMode(LevelInterlockMode mode) {
    if (mode != LEVEL_INTERLOCK_NORMAL && mode != LEVEL_INTERLOCK_CARRERA &&
        mode != LEVEL_INTERLOCK_INDEP) {
        return false;
    }
    levelInterlockMode = mode;
    PreferencesManager::saveConfig("lvl_ilock", String(getLevelInterlockModeName()));
    refreshTankLevelOkFromAggregate();
    Serial.printf("[LEVEL] interlock_mode=%s water_level_ok=%d\n",
                  getLevelInterlockModeName(), tankLevelOk ? 1 : 0);
    return true;
}

void HydroControl::loadLevelInterlockModeFromNVS() {
    String mode;
    if (PreferencesManager::loadConfig("lvl_ilock", mode)) {
        mode.toLowerCase();
        if (mode == "carrera") {
            levelInterlockMode = LEVEL_INTERLOCK_CARRERA;
        } else if (mode == "indep") {
            levelInterlockMode = LEVEL_INTERLOCK_INDEP;
        } else {
            levelInterlockMode = LEVEL_INTERLOCK_NORMAL;
        }
    } else {
        levelInterlockMode = LEVEL_INTERLOCK_NORMAL;
    }
    Serial.printf("[LEVEL] interlock_mode loaded=%s\n", getLevelInterlockModeName());
}

void HydroControl::accountRadioHold() {
    const bool held = EspNowChannelPolicy::isProvisioningStaSuspendActive();
    const unsigned long now = millis();
    if (held) {
        if (!radioHold_) {
            radioHold_ = true;
            radioHoldStartMs_ = now;
        }
        return;
    }
    if (!radioHold_) {
        return;
    }
    const unsigned long heldMs = now - radioHoldStartMs_;
    radioHold_ = false;
    if (lastPhValidMs != 0) {
        lastPhValidMs += heldMs;
    }
    if (lastEcValidMs != 0) {
        lastEcValidMs += heldMs;
    }
    if (lastTempValidMs != 0) {
        lastTempValidMs += heldMs;
    }
}

bool HydroControl::isPhValidForTelemetry() const {
    if (!phValid || !isfinite(pH)) {
        return false;
    }
    if (radioHold_) {
        return true;
    }
    return (millis() - lastPhValidMs) <= SENSOR_READING_STALE_MS;
}

bool HydroControl::isEcValidForTelemetry() const {
    if (!ecValid || !isfinite(ec)) {
        return false;
    }
    if (radioHold_) {
        return true;
    }
    return (millis() - lastEcValidMs) <= SENSOR_READING_STALE_MS;
}

bool HydroControl::isTempValidForTelemetry() const {
    if (!tempValid || !isfinite(temperature) || temperature <= 0.0f) {
        return false;
    }
    if (radioHold_) {
        return true;
    }
    return (millis() - lastTempValidMs) <= SENSOR_READING_STALE_MS;
}

unsigned long HydroControl::getEcValidAgeMs() const {
    if (lastEcValidMs == 0) {
        return ULONG_MAX;
    }
    return millis() - lastEcValidMs;
}

unsigned long HydroControl::getPhValidAgeMs() const {
    if (lastPhValidMs == 0) {
        return ULONG_MAX;
    }
    return millis() - lastPhValidMs;
}

unsigned long HydroControl::getTempValidAgeMs() const {
    if (lastTempValidMs == 0) {
        return ULONG_MAX;
    }
    return millis() - lastTempValidMs;
}

void HydroControl::updateSensors() {
    static unsigned long lastSensorDebugLog = 0;
    const unsigned long nowMs = millis();
    sensorsOk = true;

#if HIDRO_ENABLE_DS18B20_FALLBACK
    auto readDs18b20Fallback = [this, nowMs]() {
        sensors.requestTemperatures();
        const float tempReading = sensors.getTempCByIndex(0);
        if (tempReading != -127.0f && isValidWaterTempReading(tempReading) && tempReading > 0.0f) {
            temperature = tempReading;
            tempValid = true;
            lastTempValidMs = nowMs;
        } else if (!tempValid) {
            tempValid = false;
            temperature = NAN;
            sensorsOk = false;
        }
    };
#endif

#if !USE_PH_MODBUS_SENSOR
#if HIDRO_ENABLE_DS18B20_FALLBACK
    readDs18b20Fallback();
#endif
    float phReading = pHSensor->readPH(PH_PIN);
    const uint32_t phPinMv = analogReadMilliVolts(PH_PIN);
    if (isfinite(phReading) && isValidPhReading(phReading)) {
        pH = phReading;
        phValid = true;
        lastPhValidMs = nowMs;
    } else {
        phValid = false;
        pH = NAN;
        sensorsOk = false;
    }
#else
    const uint32_t phPinMv = 0;
    // Temp agua = Modbus pH; no OneWire en GPIO4 (YF-B5)
#endif

    if (ecSensor) {
        const float tempForEc = isfinite(temperature) ? temperature : 25.0f;
        ecSensor->updateLiquidTemperatureC(tempForEc);
        ecSensor->tick();

        if (ecSensor->consumeWindowReady()) {
#if USE_PH_MODBUS_SENSOR
            if (phModbusSensor) {
                const float phReading = phModbusSensor->readPH();
                const float modbusTempC = phModbusSensor->lastTempC();
                if (isfinite(phReading) && isValidPhReading(phReading)) {
                    pH = phReading;
                    phValid = true;
                    lastPhValidMs = nowMs;
                } else {
                    phValid = false;
                    pH = NAN;
                    sensorsOk = false;
                }
                if (isfinite(modbusTempC) && isValidWaterTempReading(modbusTempC) && modbusTempC > 0.0f) {
                    temperature = modbusTempC;
                    tempValid = true;
                    lastTempValidMs = nowMs;
                } else if (!tempValid) {
                    tempValid = false;
                    temperature = NAN;
                }
            }
#endif
            const float ecReading = ecSensor->ecMeanMicrosiemensPerCm();
            const float pinMv = ecSensor->lastPinVolts() * 1000.0f;
            bool windowEcValid = false;
            if (isfinite(ecReading) && ecReading >= MIN_EC && ecReading <= MAX_EC &&
                isValidEcMicroSiemens(ecReading)) {
                ec = ecReading;
                ecValid = true;
                windowEcValid = true;
                lastEcValidMs = nowMs;
            } else {
                ecValid = false;
                ec = NAN;
                sensorsOk = false;
            }

#if USE_PH_MODBUS_SENSOR && HIDRO_EC_REQUIRES_PH_MODBUS
            if (!phValid) {
                if (windowEcValid) {
                    static unsigned long lastEcCouplingLogMs = 0;
                    if (nowMs - lastEcCouplingLogMs >= 30000UL) {
                        lastEcCouplingLogMs = nowMs;
                        Serial.println("[EC] omitida — pH Modbus inválido (HIDRO_EC_REQUIRES_PH_MODBUS)");
                    }
                }
                ecValid = false;
                ec = NAN;
                windowEcValid = false;
                sensorsOk = false;
            }
#endif

            static float lastLogMv = -1.0f;
            static float lastLogEc = -1.0f;
            static unsigned long lastEcWindowLogMs = 0;
            const bool mvChanged = lastLogMv < 0.0f ||
                fabsf(pinMv - lastLogMv) > fmaxf(50.0f, lastLogMv * 0.05f);
            const bool ecChanged = lastLogEc < 0.0f ||
                (isfinite(ecReading) && lastLogEc >= 0.0f &&
                 fabsf(ecReading - lastLogEc) > fmaxf(50.0f, lastLogEc * 0.05f));
            const bool timeDue = (nowMs - lastEcWindowLogMs) >= 30000UL;
            if (mvChanged || ecChanged || timeDue) {
                lastEcWindowLogMs = nowMs;
                lastLogMv = pinMv;
                lastLogEc = isfinite(ecReading) ? ecReading : -1.0f;
                Serial.printf("[EC WINDOW] mV=%.0f ec=%.0f valid=%d\n",
                    pinMv,
                    isfinite(ecReading) ? ecReading : -1.0f,
                    windowEcValid ? 1 : 0);
            }
        }
    } else {
        ecValid = false;
        ec = NAN;
        sensorsOk = false;
    }

    if (nowMs - lastSensorDebugLog >= 60000UL) {
        lastSensorDebugLog = nowMs;
        Serial.print("[SENSORES] pH=");
        if (isfinite(pH)) {
            Serial.printf("%.2f", pH);
        } else {
            Serial.print("--");
        }
#if USE_PH_MODBUS_SENSOR
        Serial.printf(" valid=%d | EC=", phValid ? 1 : 0);
#else
        Serial.printf(" valid=%d mV=%u | EC=", phValid ? 1 : 0, static_cast<unsigned>(phPinMv));
#endif
        if (isfinite(ec)) {
            Serial.printf("%.0f", ec);
        } else {
            Serial.print("--");
        }
        Serial.printf(" valid=%d | Temp=", ecValid ? 1 : 0);
        if (isfinite(temperature)) {
            Serial.printf("%.1f", temperature);
        } else {
            Serial.print("--");
        }
        Serial.printf(" valid=%d\n", tempValid ? 1 : 0);
    }

    // Niveles L1-L4: poll en pollDiscreteLevels() (200 ms, antes de Modbus/EC)
#if HIDRO_SIMULATE_WATER_LEVELS
    tankLevelOk = true;
#else
    if (levelInterlockMode == LEVEL_INTERLOCK_INDEP) {
        tankLevelOk = true;
    } else if (levelBank.isAvailable()) {
        refreshTankLevelOkFromAggregate();
    } else {
        tankLevelOk = false;
    }
#endif
}

bool HydroControl::isLevelWet(int levelIndex) const {
#if HIDRO_SIMULATE_WATER_LEVELS
    if (levelIndex >= 1 && levelIndex <= 4) {
        return true;
    }
    return false;
#else
    if (levelIndex < 1 || levelIndex > 4) {
        return false;
    }
    if (!levelBank.isAvailable() && !levelBank.hasSample()) {
        return false;
    }
    return levelBank.isWet(levelIndex);
#endif
}

const char* HydroControl::getWaterLevelAggregate() const {
#if HIDRO_SIMULATE_WATER_LEVELS
    return "alto";
#else
    if (levelBank.isAvailable() || levelBank.hasSample()) {
        return levelBank.getWaterLevel();
    }
    return "vazio";
#endif
}

void HydroControl::showMessage(String msg) {
    if (msg.length() > 0) {
        Serial.printf("[Hydro] %s\n", msg.c_str());
    }
}

static void logPcf8574BusScan() {
    char line[128];
    int n = snprintf(line, sizeof(line), "[I2C]");
    for (uint8_t addr = 0x20; addr <= 0x27; addr++) {
        Wire.beginTransmission(addr);
        const uint8_t st = Wire.endTransmission();
        if (n < (int)sizeof(line) - 20) {
            n += snprintf(line + n, sizeof(line) - n, " 0x%02X=%s", addr, st == 0 ? "ACK" : "NACK");
        }
    }
    Serial.println(line);
}

bool HydroControl::writeLocalPumpPin(int relay, bool logicalOn) {
    if (relay < 0 || relay >= 8) {
        return false;
    }
    const uint8_t physical = logicalOn ? LOW : HIGH;
    pcf2.write((uint8_t)relay, physical);
    const int err = pcf2.lastError();
    if (err != PCF8574_OK) {
        Serial.printf("[PCF2] write R%d lastError=%d\n", relay + 1, err);
        logPcf8574BusScan();
        pcf2_ok = false;
        return false;
    }
    relayStates[relay] = logicalOn;
    pcf2_ok = true;
    return true;
}

bool HydroControl::setRelay(int relay, bool desiredState, int seconds) {
    if (relay < 0 || relay >= 8) {
        Serial.printf("❌ [RELAY] Índice inválido: %d (deve ser 0-7)\n", relay);
        return false;
    }

    if (relayStates[relay] == desiredState && seconds == 0) {
        Serial.printf("ℹ️ [RELAY] Relé %d já está %s\n", relay + 1, desiredState ? "ON" : "OFF");
        return true;
    }

    if (!writeLocalPumpPin(relay, desiredState)) {
        return false;
    }

    Serial.printf("🔌 [R%d] Relé %d → %s",
        relay,
        relay,
        desiredState ? "LIGADO" : "DESLIGADO"
    );

    if (seconds > 0 && relayStates[relay]) {
        startTimes[relay] = millis();
        timerSeconds[relay] = seconds;
        Serial.printf(" (timer: %d segundos)", seconds);
    }

    Serial.println();
    return true;
}

bool HydroControl::toggleRelay(int relay, int seconds) {
    if (relay < 0 || relay >= 8) {
        Serial.printf("❌ [RELAY] Índice inválido: %d (deve ser 0-7)\n", relay);
        return false;
    }

    if (!writeLocalPumpPin(relay, !relayStates[relay])) {
        return false;
    }

    Serial.printf("🔌 [R%d] Relé %d → %s",
        relay,
        relay,
        relayStates[relay] ? "LIGADO" : "DESLIGADO"
    );

    if (seconds > 0 && relayStates[relay]) {
        startTimes[relay] = millis();
        timerSeconds[relay] = seconds;
        Serial.printf(" (timer: %d segundos)", timerSeconds[relay]);
    } else {
        startTimes[relay] = 0;
        timerSeconds[relay] = 0;
    }

    Serial.println();
    return true;
}

void HydroControl::checkRelayTimers() {
    unsigned long currentMillis = millis();

    for(int i = 0; i < 8; i++) {  // ✅ Apenas 8 relés (0-7) no PCF2
        if(relayStates[i] && timerSeconds[i] > 0) {
            if((currentMillis - startTimes[i]) / 1000 >= timerSeconds[i]) {
                if (writeLocalPumpPin(i, false)) {
                    Serial.printf("⏰ [R%d] Timer expirado - desligando automaticamente\n", i);
                } else {
                    Serial.printf("⏰ [R%d] Timer expirado — write PCF2 falhou\n", i);
                }
                
                timerSeconds[i] = 0;
                startTimes[i] = 0;
            }
        }
    }
}

void HydroControl::updateSensorData(float temp, float humidity, float ph, float ecUsCm) {
    temperature = temp;
    pH = ph;
    ec = ecUsCm;
    ecValid = isfinite(ecUsCm) && isValidEcMicroSiemens(ecUsCm);
}

void HydroControl::updateRelayTimers() {
    checkRelayTimers();
}

String HydroControl::getTankStatus() {
#if HIDRO_SIMULATE_WATER_LEVELS
    return "CHEIO";
#else
    if (!levelBank.isAvailable()) {
        return "ERRO";  // PCF offline
    }
    const char* wl = levelBank.getWaterLevel();
    if (!wl) {
        return "ERRO";
    }
    if (strcmp(wl, "alto") == 0 || strcmp(wl, "medio_alto") == 0) {
        return "CHEIO";
    }
    if (strcmp(wl, "medio") == 0 || strcmp(wl, "baixo") == 0) {
        return "MÉDIO";
    }
    if (strcmp(wl, "vazio") == 0) {
        return "BAIXO";
    }
    return "ERRO";
#endif
}

float HydroControl::getWaterTemp() {
    return temperature;
}

bool HydroControl::isAutoDosingPausedByInterlock() const {
#if !HIDRO_SIMULATE_WATER_LEVELS
    if (!tankLevelOk) {
        return true;
    }
#endif
    if (dilutionState != DILUTION_IDLE) {
        return true;
    }
    if (tankProcedureHoldCount > 0) {
        return true;
    }
    if (getCirculationMixStatus() != 0) {
        return true;
    }
    return false;
}

uint8_t HydroControl::getCirculationMixStatus() const {
    if (circulationMixStatusCallback) {
        return circulationMixStatusCallback(circulationMixStatusCallbackUserData);
    }
    if (circulationMixOkCallback &&
        !circulationMixOkCallback(circulationMixOkCallbackUserData)) {
        return 2;  // Inactive (legacy bool callback)
    }
    return 0;
}

void HydroControl::setTankProcedureActive(bool active) {
    if (active) {
        tankProcedureHoldCount++;
        if (tankProcedureHoldCount == 1) {
            Serial.println(
                "🔒 [INTERLOCK P1] Auto EC/pH pausados — procedimento de tanque ativo "
                "(block_auto e/ou priority >= limiar)");
        }
        return;
    }
    if (tankProcedureHoldCount > 0) {
        tankProcedureHoldCount--;
    }
    if (tankProcedureHoldCount == 0) {
        Serial.println("🔓 [INTERLOCK P1] Auto EC/pH liberados — procedimento de tanque terminou");
    }
}

// ✅ Função para verificar e ajustar EC automaticamente
void HydroControl::checkAutoEC() {
    if (!autoECEnabled) {
        return;
    }
    if (!dosingArmed_) {
        return;
    }

    {
        static unsigned long lastDebugPrint = 0;
        unsigned long now = millis();
        if (now - lastDebugPrint >= 30000) {
            lastDebugPrint = now;
            Serial.printf("   💡 Valores: setpoint=%.0f ec=%.0f base_dose=%.2f\n",
                ecSetpoint, ec, ecController.getBaseDose());
        }
    }

    if (isAutoDosingPausedByInterlock()) {
        static unsigned long lastEcInterlockLog = 0;
        const unsigned long nowMs = millis();
        if (nowMs - lastEcInterlockLog >= 60000UL) {
            lastEcInterlockLog = nowMs;
            if (!tankLevelOk) {
                Serial.println("⚠️ [AUTO EC] Pausado — nível de água baixo (water_level_ok=false)");
            } else if (dilutionState != DILUTION_IDLE || tankProcedureHoldCount > 0) {
                Serial.println("⚠️ [AUTO EC] Pausado — diluição/script tanque P1 activo");
            } else {
                const uint8_t circ = getCirculationMixStatus();
                if (circ == 1) {
                    Serial.println("⚠️ [AUTO EC] Pausado — bomba de circulação não tipada");
                } else {
                    Serial.println("⚠️ [AUTO EC] Pausado — recirculação inactiva (bomba OFF)");
                }
            }
        }
        return;
    }

    if (currentState != IDLE) {
        return;
    }

    if (dilutionState != DILUTION_IDLE) {
        return;
    }

    if (!ecValid) {
        static unsigned long lastEcNotReadyLog = 0;
        const unsigned long nowMs = millis();
        if (nowMs - lastEcNotReadyLog >= 60000UL) {
            lastEcNotReadyLog = nowMs;
            Serial.println("⚠️ [AUTO EC] EC no listo (ventana pendiente o fuera de rango plausible)");
        }
        return;
    }

    // Verificar intervalo de verificação
    unsigned long currentMillis = millis();
    unsigned long checkInterval = autoECIntervalSeconds > 0 ? 
        (autoECIntervalSeconds * 1000UL) : EC_CHECK_INTERVAL;
    
    if (currentMillis - lastECCheck < checkInterval) {
        return;  // Ainda não é hora de verificar
    }
    
    lastECCheck = currentMillis;
    lastECCheckAtMs = currentMillis;

    tickConsumoEcWindow();

    float ecForControl = ec;
#if !HIDRO_DEV_RELAX_SENSORS
    if (!isValidEcMicroSiemens(ec)) {
        static unsigned long lastInvalidEcLog = 0;
        if (currentMillis - lastInvalidEcLog >= 60000) {
            lastInvalidEcLog = currentMillis;
            Serial.printf("⚠️ [AUTO EC] Lectura EC inválida (%.0f µS/cm) — omitiendo dosaje\n", ec);
        }
        return;
    }
#endif

    const bool consumoArmed = consumoEc24hDilutePending;
    const bool overshoot =
        ecDilutionController.needsDilution(ecSetpoint, ecForControl, ecTolerance);
    if (!dilutionAutoEnabled && (overshoot || consumoArmed)) {
        Serial.println("[DILUTION] auto apagado — el overshoot espera");
    }
    if ((autoECEnabled && dilutionAutoEnabled && overshoot) ||
        (consumoArmed && dilutionAutoEnabled)) {
        float volumeL = ecDilutionController.calculateDrainVolumeLiters(
            ecSetpoint, ecForControl, ecController.getVolume());
        if (volumeL >= 0.1f) {
            if (volumeL > dilutionMaxVolumeL) {
                volumeL = dilutionMaxVolumeL;
            }
            if (dilutionRadioBlocked()) {
                consumoEc24hDilutePending = consumoArmed;
                lastECCheck = currentMillis - checkInterval + 2000UL;
                static unsigned long lastRadioLog = 0;
                if (currentMillis - lastRadioLog >= 5000UL) {
                    lastRadioLog = currentMillis;
                    Serial.println("[DILUTION] radio en provisioning — el ciclo espera");
                }
                return;
            }
            consumoEc24hDilutePending = false;
            Serial.printf("\n🤖 [AUTO DILUTION] overshoot → %.2f L (dreno+reposição)\n", volumeL);
            startEcDilution(volumeL, "auto");
        }
        return;
    }

    // Verificar se precisa de ajuste (tolerância configurável — default 50 µS/cm)
    const bool needsAdj = ecController.needsAdjustment(ecSetpoint, ecForControl, ecTolerance)
        || consumoEc24hHungerPending;
    consumoEc24hHungerPending = false;
    const float ecError = ecSetpoint - ec;
    float dosageML = 0.0f;
    float dosageTime = 0.0f;
    bool applied = false;
    String seqForMetric;

    if (needsAdj) {
        dosageML = ecController.calculateDosage(ecSetpoint, ecForControl);
        dosageML *= ecAggressiveness;

        if (dosageML > 0.1f) {
            dosageTime = ecController.calculateDosageTime(dosageML);

            Serial.println("\n🤖 === CONTROLE AUTOMÁTICO EC ===");
            Serial.printf("📊 EC Atual: %.0f µS/cm\n", ec);
            Serial.printf("🎯 EC Setpoint: %.0f µS/cm\n", ecSetpoint);
            Serial.printf("⚡ Erro: %.0f µS/cm\n", ecError);
            Serial.printf("📐 k=%.4f %s  A=%.2f  (q por bomba no split)\n",
                ecController.getKValue(),
                ecController.hasLearnedK() ? "(aprendido)" : "(receta)",
                ecAggressiveness);
            Serial.printf("💧 u(t) calculado: %.3f ml (proporção milimétrica)\n", dosageML);
            Serial.printf("⏱️ Tempo de dosagem: %.2f segundos\n", dosageTime);
            Serial.printf("⏱️  Tempo de dosagem: %.1f segundos\n", dosageTime);
            Serial.println("================================\n");

            if (currentState == IDLE) {
                startSimpleSequentialDosage(dosageML, ecSetpoint, ec);
                applied = true;
                seqForMetric = currentSequenceId;
            } else {
                Serial.println("⚠️  Auto EC: Sistema sequencial já ativo - aguardando conclusão");
            }
        } else {
            Serial.printf("ℹ️  Auto EC: Dosagem muito pequena (%.3f ml) - ignorada\n", dosageML);
        }
    } else {
        static unsigned long lastNoAdjustLog = 0;
        if (currentMillis - lastNoAdjustLog > 60000) {
            lastNoAdjustLog = currentMillis;
            float error = abs(ecSetpoint - ec);
            Serial.printf("✅ Auto EC: Sem ajuste necessário (Erro: %.0f µS/cm, Tolerância: %.0f µS/cm)\n", error, ecTolerance);
        }
    }

    emitEcControllerMetric(needsAdj, applied, dosageML, dosageTime, ecError, seqForMetric);
}

bool HydroControl::isAutoEcCycleActive() const {
    return currentState != IDLE || dilutionState != DILUTION_IDLE;
}

void HydroControl::completeAutoEcGracefulStopIfNeeded() {
    if (!autoECGracefulStopPending) {
        return;
    }
    autoECGracefulStopPending = false;
    Serial.println(
        "✅ [AUTO EC] Secuencia proporcional/recirc concluida apos desativar — parado");
    notifyEcOperationChanged();
}

// ✅ Máquina de estados para dosagem sequencial
static const char* kEcDoseLedgerKey = "ec_dose_open";
static const uint8_t kEcDoseLedgerMagic = 0xD1;
static const uint8_t kEcDoseLedgerVersion = 1;

String HydroControl::nutrientNameForRelay(int relay) const {
    for (int i = 0; i < activeNutrientsCount; i++) {
        if (dynamicProportions[i].active && dynamicProportions[i].relay == relay &&
            dynamicProportions[i].name.length() > 0) {
            return dynamicProportions[i].name;
        }
    }
    if (relay >= 0 && relay < 6 && pumpNameGhost_[relay][0] != '\0') {
        return String(pumpNameGhost_[relay]);
    }
    return String("R") + String(relay + 1);
}

void HydroControl::persistEcDoseLedger() {
    if (!ecDoseLedgerOpen_) {
        return;
    }
    if (!PreferencesManager::saveConfigBlob(kEcDoseLedgerKey, &ecDoseLedger_, sizeof(ecDoseLedger_))) {
        Serial.println("[DOSE] no se pudo guardar el plan");
    }
}

void HydroControl::openEcDoseLedger() {
    memset(&ecDoseLedger_, 0, sizeof(ecDoseLedger_));
    ecDoseLedger_.magic = kEcDoseLedgerMagic;
    ecDoseLedger_.version = kEcDoseLedgerVersion;
    ecDoseLedger_.open = 1;
    ecDoseLedger_.phase = 0;
    ecDoseLedger_.count = (uint8_t)totalNutrients;
    for (int i = 0; i < totalNutrients && i < 8; i++) {
        ecDoseLedger_.relay[i] = (uint8_t)nutrients[i].relay;
        ecDoseLedger_.plannedMl[i] = nutrients[i].dosageML;
        ecDoseLedger_.deliveredMl[i] = 0.0f;
        Serial.printf("[DOSE] plan %s relé %d %.3fml\n",
                      nutrients[i].name.c_str(), nutrients[i].relay + 1, nutrients[i].dosageML);
    }
    ecDoseLedgerOpen_ = true;
    persistEcDoseLedger();
}

void HydroControl::clearEcDoseLedger() {
    ecDoseLedgerOpen_ = false;
    memset(&ecDoseLedger_, 0, sizeof(ecDoseLedger_));
    PreferencesManager::removeConfig(kEcDoseLedgerKey);
}

void HydroControl::noteEcPulseDelivered(float chunkMl) {
    if (!ecDoseLedgerOpen_ || chunkMl <= 0.0f) {
        return;
    }
    if (currentNutrientIndex < 0 || currentNutrientIndex >= ecDoseLedger_.count ||
        currentNutrientIndex >= 8) {
        return;
    }
    float& delivered = ecDoseLedger_.deliveredMl[currentNutrientIndex];
    delivered += chunkMl;
    const float planned = ecDoseLedger_.plannedMl[currentNutrientIndex];
    if (delivered > planned) {
        delivered = planned;
    }
    persistEcDoseLedger();
    Serial.printf("[DOSE] pulso cerrado %s %.3f/%.3fml\n",
                  nutrients[currentNutrientIndex].name.c_str(), delivered, planned);
}

void HydroControl::markEcDoseRecircPhase() {
    if (!ecDoseLedgerOpen_) {
        return;
    }
    ecDoseLedger_.phase = 1;
    persistEcDoseLedger();
}

bool HydroControl::resumeInterruptedEcDose() {
    if (currentState != IDLE) {
        return false;
    }
    EcDoseLedger loaded;
    memset(&loaded, 0, sizeof(loaded));
    if (!PreferencesManager::loadConfigBlob(kEcDoseLedgerKey, &loaded, sizeof(loaded))) {
        return false;
    }
    if (loaded.magic != kEcDoseLedgerMagic || loaded.version != kEcDoseLedgerVersion ||
        loaded.open != 1 || loaded.count == 0 || loaded.count > 8) {
        clearEcDoseLedger();
        return false;
    }

    ecGainLearnPending = false;
    ecDoseLedger_ = loaded;
    ecDoseLedgerOpen_ = true;

    if (loaded.phase == 1) {
        currentState = RECIRCULATING;
        stateStartTime = millis();
        totalNutrients = loaded.count;
        currentNutrientIndex = loaded.count;
        Serial.println("[DOSE] retoma solo la recirculacion");
        showMessage("Recirculando...");
        notifyPhysicalRecirc(true, "ec");
        notifyEcOperationChanged();
        return true;
    }

    totalNutrients = 0;
    currentNutrientIndex = 0;
    for (int i = 0; i < loaded.count; i++) {
        const float remaining = loaded.plannedMl[i] - loaded.deliveredMl[i];
        if (remaining <= 0.001f) {
            continue;
        }
        const int relay = loaded.relay[i];
        const float q = getFlowRateMlPerSecForRelay(relay);
        if (q < 0.01f) {
            Serial.printf("[DOSE] relé %d sin caudal — quedan %.3fml sin retomar\n",
                          relay + 1, remaining);
            continue;
        }
        nutrients[totalNutrients].name = nutrientNameForRelay(relay);
        nutrients[totalNutrients].relay = relay;
        nutrients[totalNutrients].dosageML = remaining;
        nutrients[totalNutrients].flowRateMlPerS = q;
        nutrients[totalNutrients].durationMs = (int)((remaining / q) * 1000.0f);
        if (nutrients[totalNutrients].durationMs < 100) {
            nutrients[totalNutrients].durationMs = 100;
        }
        Serial.printf("[DOSE] retoma %s relé %d falta=%.3fml\n",
                      nutrients[totalNutrients].name.c_str(), relay + 1, remaining);
        totalNutrients++;
    }

    if (totalNutrients == 0) {
        bool anyPlanned = false;
        for (int i = 0; i < loaded.count; i++) {
            if (loaded.plannedMl[i] - loaded.deliveredMl[i] > 0.001f) {
                anyPlanned = true;
                break;
            }
        }
        if (anyPlanned) {
            Serial.println("[DOSE] plan abierto sin caudal — se conserva");
            return false;
        }
        if (tempoRecirculacaoSeconds > 0) {
            markEcDoseRecircPhase();
            currentState = RECIRCULATING;
            stateStartTime = millis();
            currentNutrientIndex = loaded.count;
            Serial.println("[DOSE] nutrientes cerrados — retoma recirculacion");
            showMessage("Recirculando...");
            notifyPhysicalRecirc(true, "ec");
            notifyEcOperationChanged();
            return true;
        }
        clearEcDoseLedger();
        return false;
    }

    openEcDoseLedger();
    beginEcNutrientPulses();
    return currentState != IDLE;
}

void HydroControl::beginEcNutrientPulses() {
    if (currentNutrientIndex < 0 || currentNutrientIndex >= totalNutrients) {
        return;
    }
    SimpleNutrient& n = nutrients[currentNutrientIndex];
    pulseRemainingMl = n.dosageML;
    pulseIndex = 0;
    Serial.printf("🚀 [DOSAGEM] Iniciando: %s total=%.3fml pulse_ml=%.2f gap=%.2fs Relé %d\n",
        n.name.c_str(), n.dosageML, ecPulseMl, ecPulseGapSec, n.relay + 1);
    String displayMsg = n.name + ": " + String(n.dosageML, 2) + "ml";
    showMessage(displayMsg);
    startEcPulseOn();
}

bool HydroControl::startEcPulseOn() {
    if (currentNutrientIndex < 0 || currentNutrientIndex >= totalNutrients) {
        return false;
    }
    if (pulseRemainingMl <= 0.001f) {
        return false;
    }
    SimpleNutrient& n = nutrients[currentNutrientIndex];
    float q = n.flowRateMlPerS;
    if (q < 0.01f) {
        Serial.printf("⚠️ [PULSO EC] %s sem flowRate Calibragem — pulso ignorado\n",
            n.name.c_str());
        pulseRemainingMl = 0;
        return false;
    }
    pulseChunkMl = (pulseRemainingMl < ecPulseMl) ? pulseRemainingMl : ecPulseMl;
    pulseOnDurationMs = (unsigned long)((pulseChunkMl / q) * 1000.0f);
    if (pulseOnDurationMs < 100UL) {
        pulseOnDurationMs = 100UL;
    }
    pulseIndex++;
    Serial.printf("💉 [PULSO EC] #%d %s chunk=%.3fml restante=%.3f ON=%lums Relé %d\n",
        pulseIndex, n.name.c_str(), pulseChunkMl, pulseRemainingMl - pulseChunkMl,
        pulseOnDurationMs, n.relay + 1);
    if (n.relay >= 0 && n.relay < 8) {
        writeLocalPumpPin(n.relay, true);
    }
    currentState = DOSING;
    stateStartTime = millis();
    notifyEcOperationChanged();
    return true;
}

void HydroControl::advanceAfterEcNutrientComplete(unsigned long now) {
    SimpleNutrient& current = nutrients[currentNutrientIndex];
    emitNutrientDoseEvent(current);
    currentNutrientIndex++;

    if (currentNutrientIndex >= totalNutrients) {
        Serial.println("✅ SEQUÊNCIA COMPLETA - TODOS OS NUTRIENTES DOSADOS!");
        if (tempoRecirculacaoSeconds > 0) {
            markEcDoseRecircPhase();
            currentState = RECIRCULATING;
            stateStartTime = now;
            Serial.printf("⏳ [RECIRC] Aguardando %lu s (tempo_recirculacao)...\n",
                tempoRecirculacaoSeconds);
            showMessage("Recirculando...");
            notifyPhysicalRecirc(true, "ec");
            notifyEcOperationChanged();
        } else {
            clearEcDoseLedger();
            currentState = IDLE;
            totalNutrients = 0;
            currentNutrientIndex = 0;
            currentSequenceId = "";
            showMessage("Sequencia OK!");
            learnEcGainAfterSequence();
            completeAutoEcGracefulStopIfNeeded();
            notifyEcOperationChanged();
        }
    } else {
        currentState = WAITING;
        stateStartTime = now;
        Serial.printf("⏳ Aguardando %ds antes do próximo nutriente...\n", intervalSeconds);
        showMessage("Aguardando...");
        notifyEcOperationChanged();
    }
}

void HydroControl::setDosingArmed(bool armed) {
    if (dosingArmed_ == armed) {
        return;
    }
    dosingArmed_ = armed;
    PreferencesManager::saveConfigInt("dosing_armed", armed ? 1 : 0);
    const bool doseBusy = currentState != IDLE || dilutionState != DILUTION_IDLE ||
                          phAutoState != PH_IDLE;
    Serial.printf("[ARM] candado %s — Auto EC/pH %s\n",
                  armed ? "ACTIVO" : "INACTIVO",
                  armed ? "autorizados" : "sin ciclo nuevo");
    if (!armed && doseBusy) {
        Serial.println("[ARM] INACTIVO — la dosis en curso termina y guarda el K");
    }
}

void HydroControl::processSimpleSequential() {
    if (currentState == IDLE) {
        return;
    }
    
    unsigned long currentTime = millis();
    
    if (currentState == RECIRCULATING) {
        unsigned long elapsedSec = (currentTime - stateStartTime) / 1000UL;
        if (elapsedSec >= tempoRecirculacaoSeconds) {
            notifyPhysicalRecirc(false, "ec");
            Serial.println("✅ [RECIRC] Tempo de recirculação concluído");
            clearEcDoseLedger();
            currentState = IDLE;
            totalNutrients = 0;
            currentNutrientIndex = 0;
            currentSequenceId = "";
            showMessage("Recirc OK");
            learnEcGainAfterSequence();
            completeAutoEcGracefulStopIfNeeded();
            notifyEcOperationChanged();
        }
        return;
    }
    
    if (currentState == DOSING) {
        unsigned long elapsedTime = currentTime - stateStartTime;
        if (elapsedTime >= pulseOnDurationMs) {
            SimpleNutrient& current = nutrients[currentNutrientIndex];
            if (current.relay >= 0 && current.relay < 8) {
                writeLocalPumpPin(current.relay, false);
                Serial.printf("🔴 [PULSO EC] Relé %d OFF após %.3fs (chunk=%.3fml)\n",
                    current.relay + 1, pulseOnDurationMs / 1000.0, pulseChunkMl);
            }
            pulseRemainingMl -= pulseChunkMl;
            if (pulseRemainingMl < 0.0f) {
                pulseRemainingMl = 0.0f;
            }
            noteEcPulseDelivered(pulseChunkMl);

            if (pulseRemainingMl > 0.001f) {
                if (ecPulseGapSec > 0.0f) {
                    currentState = PULSE_GAP;
                    stateStartTime = millis();
                    Serial.printf("⏳ [GAP EC] %.2fs até próximo pulso (restante=%.3fml)\n",
                        ecPulseGapSec, pulseRemainingMl);
                    notifyEcOperationChanged();
                } else {
                    startEcPulseOn();
                }
            } else {
                advanceAfterEcNutrientComplete(currentTime);
            }
        }
    } else if (currentState == PULSE_GAP) {
        const unsigned long gapMs = (unsigned long)(ecPulseGapSec * 1000.0f);
        if (currentTime - stateStartTime >= gapMs) {
            startEcPulseOn();
        }
    } else if (currentState == WAITING) {
        if (currentTime - stateStartTime >= (intervalSeconds * 1000UL)) {
            beginEcNutrientPulses();
        }
    }
}

// ✅ Iniciar dosagem sequencial automática
void HydroControl::startSimpleSequentialDosage(float totalML, float ecSetpoint, float ecActual) {
    // Se já há uma dosagem ativa, não iniciar nova
    if (currentState != IDLE || ecDoseLedgerOpen_) {
        Serial.println("⚠️  Sistema já ativo - ignorando nova dosagem");
        return;
    }
    
    Serial.println("\n🔄 INICIANDO DOSAGEM SEQUENCIAL AUTOMÁTICA...");
    Serial.printf("💧 Total u(t): %.3f ml\n", totalML);
    Serial.printf("🎯 EC Setpoint: %.0f µS/cm\n", ecSetpoint);
    Serial.printf("📊 EC Atual: %.0f µS/cm\n", ecActual);

    currentSequenceId = String(millis());
    currentDoseSource = "auto_ec";
    lastSequenceTotalMl = totalML;
    ecGainLearnPending = true;
    ecAtLastSequenceStart = ecActual;
    ecSetpointAtLastSequence = ecSetpoint;
    
    // ===== DISTRIBUIR u(t) PROPORCIONALMENTE BASEADO EM mlPerLiter =====
    // ✅ LÓGICA: u(t) é o esforço de controle total (ml calculados)
    // ✅ Cada nutriente recebe: u(t) × (mlPerLiter / totalMlPerLiter)
    
    totalNutrients = 0;
    intervalSeconds = 3;  // Padrão: 3 segundos entre nutrientes
    
    // Verificar se temos proporções dinâmicas configuradas
    bool useDynamicProportions = (activeNutrientsCount > 0 && totalMlPerLiter > 0.0);
    
    if (useDynamicProportions) {
        // ===== USAR PROPORÇÕES DINÂMICAS (da tabela nutricional) =====
        Serial.println("📊 Distribuindo u(t) usando proporções da tabela nutricional");
        Serial.printf("   💧 u(t) total: %.3f ml\n", totalML);
        Serial.printf("   📊 Total ml/L: %.2f\n", totalMlPerLiter);
        Serial.printf("   🔢 Nutrientes ativos: %d\n", activeNutrientsCount);
        
        // Distribuir u(t) proporcionalmente para cada nutriente (só slots ativos)
        for (int i = 0; i < activeNutrientsCount && totalNutrients < 8; i++) {
            if (!dynamicProportions[i].active || dynamicProportions[i].mlPerLiter <= 0.0) {
                continue;
            }
            
            // ✅ CALCULAR DOSAGEM PROPORCIONAL
            // dosagemNutriente = u(t) × (mlPerLiter / totalMlPerLiter)
            float proportion = dynamicProportions[i].proportion;
            float nutDosage = totalML * proportion;
            float qPump = nutrientFlowRateMlPerSec(i);
            if (qPump < 0.01f) {
                Serial.printf("⚠️  %s: sem flowRate calibrado (Calibragem) — nutriente ignorado\n",
                    dynamicProportions[i].name.c_str());
                continue;
            }
            float nutTime = nutDosage / qPump;
            int durationMs = (int)(nutTime * 1000);
            
            if (durationMs < 100) durationMs = 100; // Mínimo 100ms
            
            if (nutDosage > 0.001) {
                // Unificar mesmo relé na mesma secuencia (evita dosagem duplicada)
                int existingIdx = -1;
                for (int j = 0; j < totalNutrients; j++) {
                    if (nutrients[j].relay == dynamicProportions[i].relay) {
                        existingIdx = j;
                        break;
                    }
                }

                if (existingIdx >= 0) {
                    nutrients[existingIdx].dosageML += nutDosage;
                    float q = nutrientFlowRateMlPerSec(i);
                    nutrients[existingIdx].flowRateMlPerS = q;
                    nutrients[existingIdx].durationMs = (int)((nutrients[existingIdx].dosageML / q) * 1000);
                    if (nutrients[existingIdx].durationMs < 100) {
                        nutrients[existingIdx].durationMs = 100;
                    }
                    Serial.printf("⚠️  %s: +%.3fml unificado no relé %d (slot duplicado ignorado)\n",
                        dynamicProportions[i].name.c_str(), nutDosage, dynamicProportions[i].relay + 1);
                } else {
                    float q = nutrientFlowRateMlPerSec(i);
                    nutrients[totalNutrients].name = dynamicProportions[i].name;
                    nutrients[totalNutrients].relay = dynamicProportions[i].relay;
                    nutrients[totalNutrients].dosageML = nutDosage;
                    nutrients[totalNutrients].durationMs = durationMs;
                    nutrients[totalNutrients].flowRateMlPerS = q;

                    Serial.printf("📝 %s: %.3fml (%.1f%%) [%.2f ml/L q=%.3f ml/s] → %dms → Relé %d\n",
                        dynamicProportions[i].name.c_str(),
                        nutDosage,
                        proportion * 100,
                        dynamicProportions[i].mlPerLiter,
                        nutrientFlowRateMlPerSec(i),
                        durationMs,
                        dynamicProportions[i].relay + 1);

                    totalNutrients++;
                }
            }
        }
    } else {
        Serial.println("❌ Tabela nutricional sem flowRate Calibragem — Auto EC não dosa com 1.0 ml/s legado");
    }
    
    if (totalNutrients > 0) {
        currentNutrientIndex = 0;
        Serial.printf("✅ [DOSAGEM] SISTEMA SEQUENCIAL INICIADO: %d nutrientes, intervalo %ds, pulse_ml=%.2f gap=%.2fs\n",
            totalNutrients, intervalSeconds, ecPulseMl, ecPulseGapSec);
        openEcDoseLedger();
        beginEcNutrientPulses();
    } else {
        Serial.println("❌ Nenhuma dosagem significativa para executar");
        currentState = IDLE;
    }
}

// ✅ Executar dosagem recebida do frontend
void HydroControl::executeWebDosage(JsonArray distribution, int intervalo) {
    // Se já há uma dosagem ativa, não iniciar nova
    if (currentState != IDLE || ecDoseLedgerOpen_) {
        Serial.println("⚠️  Sistema já ativo - ignorando nova dosagem web");
        return;
    }
    
    Serial.println("\n🌐 INICIANDO DOSAGEM VIA WEB...");
    currentSequenceId = String(millis());
    currentDoseSource = "web";
    ecGainLearnPending = false;
    lastSequenceTotalMl = 0.0f;
    ecAtLastSequenceStart = ec;
    ecSetpointAtLastSequence = ecSetpoint;
    
    totalNutrients = 0;
    intervalSeconds = intervalo;
    
    // ===== PROCESSAR DADOS DA WEB =====
    for (JsonVariant nutrient : distribution) {
        if (totalNutrients >= 8) break;  // Máximo 8 nutrientes
        
        String name = nutrient["name"].as<String>();
        int relay = nutrient["relay"].as<int>() - 1;  // Converter para índice (1-16 → 0-15)
        float dosageML = nutrient["dosage"].as<float>();
        float durationSec = nutrient["duration"].as<float>();
        int durationMs = (int)(durationSec * 1000);
        
        // ✅ Validar relé (0-7 para PCF2)
        if (relay < 0 || relay >= 8) {
            Serial.printf("⚠️ [DOSAGEM] Relé inválido: %d (deve ser 1-8)\n", relay + 1);
            continue;
        }
        
        if (durationMs < 100) durationMs = 100;  // Mínimo 100ms
        
        Serial.printf("📦 Web: %s → %.3fml → %dms → Relé %d\n", 
            name.c_str(), dosageML, durationMs, relay + 1);
        
        nutrients[totalNutrients].name = name;
        nutrients[totalNutrients].relay = relay;
        nutrients[totalNutrients].dosageML = dosageML;
        nutrients[totalNutrients].durationMs = durationMs;
        {
            float q = (durationMs > 0) ? (dosageML / (durationMs / 1000.0f)) : 1.0f;
            if (q < 0.01f) q = 1.0f;
            nutrients[totalNutrients].flowRateMlPerS = q;
        }
        totalNutrients++;
    }
    
    if (totalNutrients > 0) {
        currentNutrientIndex = 0;
        Serial.printf("✅ [DOSAGEM] SISTEMA WEB INICIADO: %d nutrientes, intervalo %ds, pulse_ml=%.2f gap=%.2fs\n",
            totalNutrients, intervalSeconds, ecPulseMl, ecPulseGapSec);
        openEcDoseLedger();
        beginEcNutrientPulses();
    } else {
        Serial.println("❌ Nenhum nutriente válido recebido da web");
        currentState = IDLE;
    }
}

// ✅ Cancelar dosagem em andamento (aborto imediato — boot / emergencia)
void HydroControl::cancelCurrentDosage() {
    if (dilutionState != DILUTION_IDLE) {
        Serial.println("\n🛑 CANCELANDO DILUIÇÃO EC...");
        finishDilutionSequence(false);
    }
    if (currentState != IDLE) {
        Serial.println("\n🛑 CANCELANDO DOSAGEM SEQUENCIAL EM ANDAMENTO...");

        if (currentState == RECIRCULATING) {
            notifyPhysicalRecirc(false, "ec");
        }
        
        if (currentState == DOSING || currentState == PULSE_GAP) {
            // Desligar relé atual imediatamente
            SimpleNutrient& current = nutrients[currentNutrientIndex];
            if (current.relay >= 0 && current.relay < 8) {
                writeLocalPumpPin(current.relay, false);
            }
            
            Serial.printf("🔴 Relé %d CANCELADO (era %s)\n", current.relay + 1, current.name.c_str());
        }
        
        // Resetar sistema sequencial
        currentState = IDLE;
        totalNutrients = 0;
        currentNutrientIndex = 0;
        stateStartTime = 0;
        ecGainLearnPending = false;
        clearEcDoseLedger();
        
        Serial.println("✅ DOSAGEM CANCELADA - Sistema resetado para IDLE");
        autoECGracefulStopPending = false;
        notifyEcOperationChanged();
    } else {
        Serial.println("ℹ️  Nenhuma dosagem ativa para cancelar");
    }
}

void HydroControl::emergencyStopMesh() {
    Serial.println("[URG] parada de malla");
    cancelCurrentDosage();
    if (phAutoState != PH_IDLE) {
        if (phActiveRelay >= 0 && phActiveRelay < 8) {
            writeLocalPumpPin(phActiveRelay, false);
        }
        if (phAutoState == PH_RECIRCULATING) {
            notifyPhysicalRecirc(false, "ph");
        }
        phAutoState = PH_IDLE;
        phActiveRelay = -1;
        phActivePath = PH_PATH_NONE;
        phPulseRemainingMl = 0.0f;
        clearPhDoseLedger();
        notifyPhOperationChanged();
        Serial.println("[URG] pH cortado — sin guardar K");
    }
    setDosingArmed(false);
}

bool HydroControl::abortAutoOperationsOnBoot() {
    EcPhBootSnapshot snapshot = {};
    bool hadSnapshot = StatePersistenceManager::loadEcPhBootSnapshot(snapshot);
    bool wasActive = hadSnapshot &&
        ((snapshot.lastEcState[0] != '\0' && strcmp(snapshot.lastEcState, "idle") != 0) ||
         (snapshot.lastPhState[0] != '\0' && strcmp(snapshot.lastPhState, "idle") != 0));

    cancelCurrentDosage();

    if (phAutoState != PH_IDLE) {
        if (phActiveRelay >= 0 && phActiveRelay < 8) {
            setRelay(phActiveRelay, false);
        }
        phAutoState = PH_IDLE;
        phActiveRelay = -1;
        notifyPhOperationChanged();
        wasActive = true;
    }

    StatePersistenceManager::saveEcPhBootSnapshot("idle", "idle", wasActive);
    if (resumeInterruptedEcDose() || resumeInterruptedPhDose()) {
        wasActive = true;
    } else if (wasActive) {
        Serial.println("⚠️ BOOT: ciclo Auto EC/pH interrompido — fail-safe idle");
    }
    return wasActive;
}

// ✅ Atualizar proporções dinâmicas da tabela nutricional (recebido do frontend)
void HydroControl::updateNutrientProportions(JsonArray nutrients) {
    struct PrevPump {
        char name[32];
        float flow;
        bool seen;
    };
    PrevPump prev[6];
    for (int r = 0; r < 6; r++) {
        prev[r].name[0] = '\0';
        prev[r].flow = 0.0f;
        prev[r].seen = false;
    }
    for (int i = 0; i < activeNutrientsCount; i++) {
        if (!dynamicProportions[i].active) {
            continue;
        }
        const int relay = dynamicProportions[i].relay;
        if (relay < 0 || relay >= 6) {
            continue;
        }
        prev[relay].seen = true;
        prev[relay].flow = dynamicProportions[i].flowRate;
        strncpy(prev[relay].name, dynamicProportions[i].name.c_str(), sizeof(prev[relay].name) - 1);
        prev[relay].name[sizeof(prev[relay].name) - 1] = '\0';
    }

    activeNutrientsCount = 0;
    totalMlPerLiter = 0.0;

    for (int i = 0; i < 16; i++) {
        dynamicProportions[i].name = "";
        dynamicProportions[i].relay = i;
        dynamicProportions[i].mlPerLiter = 0.0;
        dynamicProportions[i].flowRate = 0.0;
        dynamicProportions[i].proportion = 0.0;
        dynamicProportions[i].active = false;
    }
    
    // Primeiro passo: calcular totalMlPerLiter (soma de todos os mlPerLiter)
    for (JsonVariant nutrient : nutrients) {
        float mlPerLiter = nutrient["mlPerLiter"].as<float>();
        if (mlPerLiter > 0.0) {
            totalMlPerLiter += mlPerLiter;
        }
    }
    
    Serial.println("\n📊 Atualizando proporções da tabela nutricional...");
    Serial.printf("   Total ml/L: %.2f\n", totalMlPerLiter);
    
    if (totalMlPerLiter <= 0.0) {
        Serial.println("⚠️  Total ml/L é zero - proporções não podem ser calculadas");
        for (int r = 0; r < 6; r++) {
            if (prev[r].seen) {
                parkPumpLeftRecipe(r, prev[r].name, prev[r].flow);
            }
        }
        saveNutrientProportions();
        return;
    }

    float flowByRelay[16];
    for (int i = 0; i < 16; i++) {
        flowByRelay[i] = 0.0f;
    }
    for (JsonVariant nutrient : nutrients) {
        int relayNumber = nutrient["relayNumber"].as<int>();
        int relay = relayNumber - 1;
        if (relay < 0 || relay >= NUM_RELAYS || relay >= 16) {
            continue;
        }
        float q = 0.0f;
        if (nutrient.containsKey("flowRate")) {
            q = nutrient["flowRate"].as<float>();
        } else if (nutrient.containsKey("flow_rate")) {
            q = nutrient["flow_rate"].as<float>();
        }
        if (q > 0.01f) {
            flowByRelay[relay] = q;
        }
    }
    
    // Segundo passo: calcular proporções e armazenar
    for (JsonVariant nutrient : nutrients) {
        if (activeNutrientsCount >= 16) break;  // Máximo 16 nutrientes
        
        String name = nutrient["name"].as<String>();
        int relayNumber = nutrient["relayNumber"].as<int>();  // 1-16 do frontend
        int relay = relayNumber - 1;  // Converter para índice 0-15
        float mlPerLiter = nutrient["mlPerLiter"].as<float>();
        float flowRate = 0.0f;
        if (nutrient.containsKey("flowRate")) {
            flowRate = nutrient["flowRate"].as<float>();
        } else if (nutrient.containsKey("flow_rate")) {
            flowRate = nutrient["flow_rate"].as<float>();
        }
        if (flowRate < 0.0f) {
            flowRate = 0.0f;
        }
        if (flowRate <= 0.01f && relay >= 0 && relay < 16) {
            flowRate = flowByRelay[relay];
        }
        
        // Validar relé
        if (relay < 0 || relay >= NUM_RELAYS) {
            Serial.printf("⚠️  Relé inválido: %d (deve ser 1-16)\n", relayNumber);
            continue;
        }
        
        if (mlPerLiter > 0.0) {
            // ✅ CALCULAR PROPORÇÃO: mlPerLiter / totalMlPerLiter
            float proportion = mlPerLiter / totalMlPerLiter;
            
            dynamicProportions[activeNutrientsCount].name = name;
            dynamicProportions[activeNutrientsCount].relay = relay;
            dynamicProportions[activeNutrientsCount].mlPerLiter = mlPerLiter;
            dynamicProportions[activeNutrientsCount].flowRate = flowRate;
            dynamicProportions[activeNutrientsCount].proportion = proportion;
            dynamicProportions[activeNutrientsCount].active = true;
            
            Serial.printf("   ✅ %s: %.2f ml/L (%.1f%%) q=%.3f ml/s → Relé %d\n",
                name.c_str(), mlPerLiter, proportion * 100, flowRate, relayNumber);
            
            activeNutrientsCount++;
        }
    }
    
    Serial.printf("✅ %d nutrientes ativos configurados\n", activeNutrientsCount);
    Serial.println("   💡 Proporções serão usadas na próxima dosagem automática");

    bool still[6] = {false, false, false, false, false, false};
    for (int i = 0; i < activeNutrientsCount; i++) {
        const int relay = dynamicProportions[i].relay;
        if (dynamicProportions[i].active && relay >= 0 && relay < 6) {
            still[relay] = true;
        }
    }
    for (int r = 0; r < 6; r++) {
        if (prev[r].seen && !still[r]) {
            parkPumpLeftRecipe(r, prev[r].name, prev[r].flow);
        }
    }
    
    // ✅ Salvar proporções no NVS para persistência
    saveNutrientProportions();
}

// ✅ Calcular proporções a partir de mlPerLiter (função auxiliar)
void HydroControl::calculateProportionsFromMlPerLiter(JsonArray nutrients) {
    // Esta função é um alias para updateNutrientProportions
    updateNutrientProportions(nutrients);
}

// ===== PERSISTÊNCIA EM NVS =====

// ✅ Carregar configuração do Controller KP do NVS
void HydroControl::loadECControllerConfig() {
    Serial.println("\n╔════════════════════════════════════════════════════╗");
    Serial.println("║   📂 CARREGANDO EC_CONFIG DO NVS                    ║");
    Serial.println("╚════════════════════════════════════════════════════╝");
    
    // Carregar parâmetros do Controller
    float baseDose = 0.0;
    float flowRate = 0.0;
    float volume = 0.0;
    float totalMl = 0.0;
    float kp = 1.0;
    float setpoint = 0.0;
    float tolerance = 50.0f;
    int32_t autoEnabledRaw = 0;
    bool autoEnabled = false;
    int32_t intervalRaw = 30;
    int intervalSeconds = 30;
    int32_t tempoRecircSec = 60;
    
    PreferencesManager::loadConfigFloat("ec_baseDose", baseDose);
    PreferencesManager::loadConfigFloat("ec_flowRate", flowRate);
    PreferencesManager::loadConfigFloat("ec_volume", volume);
    PreferencesManager::loadConfigFloat("ec_totalMl", totalMl);
    PreferencesManager::loadConfigFloat("ec_kp", kp);
    PreferencesManager::loadConfigFloat("ec_setpoint", setpoint);
    PreferencesManager::loadConfigFloat("ec_tolerance", tolerance);
    if (PreferencesManager::loadConfigInt("ec_autoEnabled", autoEnabledRaw)) {
        autoEnabled = autoEnabledRaw != 0;
    }
    if (PreferencesManager::loadConfigInt("ec_interval", intervalRaw) && intervalRaw > 0) {
        intervalSeconds = (int)intervalRaw;
    }
    PreferencesManager::loadConfigInt("ec_tempoRecirc", tempoRecircSec);
    
    // Mostrar valores carregados
    Serial.println("📊 Valores carregados do NVS:");
    Serial.printf("   • base_dose:        %.2f µS/cm\n", baseDose);
    Serial.printf("   • flow_rate:        %.3f ml/s\n", flowRate);
    Serial.printf("   • volume:           %.2f L\n", volume);
    Serial.printf("   • total_ml:         %.2f ml/L\n", totalMl);
    Serial.printf("   • kp:               %.2f\n", kp);
    Serial.printf("   • ec_setpoint:      %.0f µS/cm\n", setpoint);
    Serial.printf("   • tolerance:        %.0f µS/cm\n", tolerance);
    Serial.printf("   • auto_enabled:     %s\n", autoEnabled ? "true" : "false");
    Serial.printf("   • intervalo_auto_ec: %d segundos\n", intervalSeconds);
    Serial.printf("   • tempo_recirculacao: %ld segundos\n", (long)tempoRecircSec);
    
    // Aplicar valores carregados
    if (baseDose > 0.0) ecController.setBaseDose(baseDose);
    if (flowRate > 0.0) ecController.setFlowRate(flowRate);
    if (volume > 0.0) ecController.setVolume(volume);
    if (totalMl > 0.0) ecController.setTotalMl(totalMl);
    if (kp > 0.0) ecController.setKp(kp);
    float kLearn = 0.0f;
    if (PreferencesManager::loadConfigFloat("ec_kLearn", kLearn) && kLearn > 0.0f) {
        ecController.setLearnedK(kLearn);
        Serial.printf("   • k aprendido:      %.4f\n", kLearn);
    }
    if (setpoint > 0.0) ecSetpoint = setpoint;
    if (tolerance > 0.0) ecTolerance = tolerance;
    autoECEnabled = autoEnabled;
    if (intervalSeconds > 0) autoECIntervalSeconds = intervalSeconds;
    if (tempoRecircSec > 0) tempoRecirculacaoSeconds = (unsigned long)tempoRecircSec;

    float pulseMl = 0.0f;
    float pulseGap = 0.0f;
    if (PreferencesManager::loadConfigFloat("ec_pulseMl", pulseMl) && pulseMl >= 0.05f) {
        if (pulseMl > 50.0f) pulseMl = 50.0f;
        ecPulseMl = pulseMl;
    }
    if (PreferencesManager::loadConfigFloat("ec_pulseGap", pulseGap) && pulseGap >= 0.0f) {
        if (pulseGap > 120.0f) pulseGap = 120.0f;
        ecPulseGapSec = pulseGap;
    }
    Serial.printf("   • pulse:            %.2f ml / %.2fs\n", ecPulseMl, ecPulseGapSec);

    float maxStep = 0.5f;
    if (PreferencesManager::loadConfigFloat("ec_maxStep", maxStep)) {
        if (maxStep < 0.05f) maxStep = 0.05f;
        if (maxStep > 1.0f) maxStep = 1.0f;
        ecAggressiveness = maxStep;
        Serial.printf("   • maxStep:          %.2f\n", ecAggressiveness);
    }
    int32_t consEc = 0;
    if (PreferencesManager::loadConfigInt("ec_cons24", consEc)) {
        consumoEc24hEnabled = consEc != 0;
        Serial.printf("   • consumo_24h:      %s\n", consumoEc24hEnabled ? "true" : "false");
    }

    int32_t dilAuto = 0;
    int32_t drainRelay = DILUTION_DRAIN_RELAY_DEFAULT;
    int32_t fillRelay = DILUTION_FILL_RELAY_DEFAULT;
    float maxVol = DILUTION_MAX_VOLUME_L_DEFAULT;
    float fillLps = DILUTION_FILL_FLOW_LPS;
    float ppl = FLOWMETER_PULSES_PER_LITER;
    const bool dilAutoSaved = PreferencesManager::loadConfigInt("dil_auto", dilAuto);
    PreferencesManager::loadConfigInt("dil_drainRelay", drainRelay);
    PreferencesManager::loadConfigInt("dil_fillRelay", fillRelay);
    PreferencesManager::loadConfigFloat("dil_maxVol", maxVol);
    PreferencesManager::loadConfigFloat("dil_fillLps", fillLps);
    PreferencesManager::loadConfigFloat("dil_ppl", ppl);
    dilutionAutoEnabled = dilAutoSaved ? (dilAuto != 0) : autoECEnabled;
    if (drainRelay >= 0 && drainRelay < 8) dilutionDrainRelay = (int)drainRelay;
    if (fillRelay >= 0 && fillRelay < 8) dilutionFillRelay = (int)fillRelay;
    if (maxVol > 0.0f) dilutionMaxVolumeL = maxVol;
    if (fillLps > 0.0f) dilutionFillFlowLps = fillLps;
    if (ppl > 0.0f) applyFlowCalibrationFromPpl(ppl);
    String drainMac;
    String fillMac;
    if (PreferencesManager::loadConfig("dil_drainMac", drainMac) && drainMac.length() > 0) {
        dilutionDrainSlaveMac = drainMac;
    }
    if (PreferencesManager::loadConfig("dil_fillMac", fillMac) && fillMac.length() > 0) {
        dilutionFillSlaveMac = fillMac;
    }
    String drainX;
    String fillX;
    if (PreferencesManager::loadConfig("dil_drainX", drainX)) {
        parseDilutionMateCsv(drainX, dilutionDrainExtra);
    }
    if (PreferencesManager::loadConfig("dil_fillX", fillX)) {
        parseDilutionMateCsv(fillX, dilutionFillExtra);
    }
    {
        int32_t savedClaim = 0;
        const uint8_t keep = (uint8_t)(dilutionSideMask(true) | dilutionSideMask(false));
        if (PreferencesManager::loadConfigInt("dil_claim", savedClaim)) {
            const uint8_t retired = (uint8_t)savedClaim & (uint8_t)~keep;
            dilutionReleaseDrain = (uint8_t)(dilutionReleaseDrain | retired);
            dilutionReleaseFill = (uint8_t)(dilutionReleaseFill | retired);
        }
        rememberDilutionClaim();
        dilutionStraySweepPending = true;
    }
    Serial.printf("   • dilution_auto:    %s\n", dilutionAutoEnabled ? "true" : "false");
    Serial.printf("   • dil_drain_relay:  %d\n", dilutionDrainRelay);
    Serial.printf("   • dil_fill_relay:   %d\n", dilutionFillRelay);
    
    Serial.println("✅ EC_CONFIG carregado e aplicado com sucesso");
    Serial.println("╚════════════════════════════════════════════════════╝\n");
}

void HydroControl::loadPHControllerConfig() {
    Serial.println("\n╔════════════════════════════════════════════════════╗");
    Serial.println("║   📂 CARREGANDO PH_CONFIG DO NVS                    ║");
    Serial.println("╚════════════════════════════════════════════════════╝");

    float setpoint = 0.0f;
    int32_t autoEnabledRaw = 0;
    bool autoEnabled = false;
    int32_t intervalSeconds = 300;

    PreferencesManager::loadConfigFloat("ph_setpoint", setpoint);
    if (PreferencesManager::loadConfigInt("ph_autoEnabled", autoEnabledRaw)) {
        autoEnabled = autoEnabledRaw != 0;
    }
    PreferencesManager::loadConfigInt("ph_interval", intervalSeconds);
    float mlAcid = 0.0f;
    float mlBase = 0.0f;
    if (PreferencesManager::loadConfigFloat("ph_ml_acid", mlAcid) && mlAcid > 0.01f) {
        mlPerPhUnitAcid = mlAcid;
    }
    if (PreferencesManager::loadConfigFloat("ph_ml_base", mlBase) && mlBase > 0.01f) {
        mlPerPhUnitBase = mlBase;
    }

    Serial.println("📊 Valores carregados do NVS (PH):");
    Serial.printf("   • ph_setpoint:       %.2f\n", setpoint);
    Serial.printf("   • auto_enabled:      %s\n", autoEnabled ? "true" : "false");
    Serial.printf("   • intervalo_auto_ph: %ld segundos\n", (long)intervalSeconds);

    if (setpoint > 0.0f) phSetpoint = setpoint;
    autoPHEnabled = autoEnabled;
    if (intervalSeconds > 0) autoPHIntervalSeconds = (int)intervalSeconds;

    float phTol = 0.0f;
    if (PreferencesManager::loadConfigFloat("ph_tol", phTol) && phTol > 0.0f) {
        phTolerance = phTol;
        Serial.printf("   • tolerancia:       %.2f\n", phTolerance);
    }
    float phPulse = 0.0f;
    float phGap = 0.0f;
    if (PreferencesManager::loadConfigFloat("ph_pulseMl", phPulse) && phPulse >= 0.05f) {
        if (phPulse > 50.0f) phPulse = 50.0f;
        phPulseMl = phPulse;
    }
    if (PreferencesManager::loadConfigFloat("ph_pulseGap", phGap) && phGap >= 0.0f) {
        if (phGap > 120.0f) phGap = 120.0f;
        phPulseGapSec = phGap;
    }
    Serial.printf("   • pulse:            %.2f ml / %.2fs\n", phPulseMl, phPulseGapSec);
    int32_t phRecirc = 0;
    if (PreferencesManager::loadConfigInt("ph_recirc", phRecirc) && phRecirc > 0) {
        phRecircSeconds = (unsigned long)phRecirc;
        Serial.printf("   • recirculacion:    %lds\n", (long)phRecirc);
    }
    int32_t relayUp = -2;
    int32_t relayDn = -2;
    if (PreferencesManager::loadConfigInt("ph_relayUp", relayUp) && relayUp >= -1 && relayUp < 8) {
        relayPhUp = (int)relayUp;
    }
    if (PreferencesManager::loadConfigInt("ph_relayDn", relayDn) && relayDn >= -1 && relayDn < 8) {
        relayPhDown = (int)relayDn;
    }
    Serial.printf("   • reles up/down:    %d / %d\n", relayPhUp, relayPhDown);
    float gainA = 0.0f;
    if (PreferencesManager::loadConfigFloat("ph_gainA", gainA) && gainA >= 0.05f) {
        if (gainA > 0.5f) gainA = 0.5f;
        phGainAlpha = gainA;
    }

    float maxStepPh = 0.5f;
    if (PreferencesManager::loadConfigFloat("ph_maxStep", maxStepPh)) {
        if (maxStepPh < 0.05f) maxStepPh = 0.05f;
        if (maxStepPh > 1.0f) maxStepPh = 1.0f;
        phAggressiveness = maxStepPh;
        Serial.printf("   • maxStep:          %.2f\n", phAggressiveness);
    }
    int32_t consPh = 0;
    if (PreferencesManager::loadConfigInt("ph_cons24", consPh)) {
        consumoPh24hEnabled = consPh != 0;
        Serial.printf("   • consumo_24h:      %s\n", consumoPh24hEnabled ? "true" : "false");
    }

    Serial.println("✅ PH_CONFIG carregado e aplicado com sucesso");
    Serial.println("╚════════════════════════════════════════════════════╝\n");
}

// ✅ Salvar configuração do Controller KP no NVS
void HydroControl::saveECControllerConfig() {
    const float baseDose = ecController.getBaseDose();
    const float flowRate = ecController.getFlowRate();
    const float volume = ecController.getVolume();
    const float totalMl = ecController.getTotalMl();
    const float kp = ecController.getKp();
    const float setpoint = ecSetpoint;
    const bool autoEnabled = autoECEnabled;
    const int interval = autoECIntervalSeconds;

    bool success = true;
    success &= PreferencesManager::saveConfigFloat("ec_baseDose", baseDose);
    success &= PreferencesManager::saveConfigFloat("ec_flowRate", flowRate);
    success &= PreferencesManager::saveConfigFloat("ec_volume", volume);
    success &= PreferencesManager::saveConfigFloat("ec_totalMl", totalMl);
    success &= PreferencesManager::saveConfigFloat("ec_kp", kp);
    success &= PreferencesManager::saveConfigFloat("ec_kLearn", ecController.getLearnedK());
    success &= PreferencesManager::saveConfigFloat("ec_setpoint", setpoint);
    success &= PreferencesManager::saveConfigFloat("ec_tolerance", ecTolerance);
    success &= PreferencesManager::saveConfigInt("ec_autoEnabled", autoEnabled ? 1 : 0);
    success &= PreferencesManager::saveConfigInt("ec_interval", interval);

    if (success) {
        Serial.printf("EC_CONFIG NVS ok auto=%d vol=%.0f iv=%d\n",
                      autoEnabled ? 1 : 0, volume, interval);
        return;
    }

    Serial.println("\n╔════════════════════════════════════════════════════╗");
    Serial.println("║   💾 ATUALIZANDO EC_CONFIG NO NVS                   ║");
    Serial.println("╚════════════════════════════════════════════════════╝");
    Serial.println("📊 Valores a serem salvos:");
    Serial.printf("   • base_dose:        %.2f µS/cm\n", baseDose);
    Serial.printf("   • flow_rate:        %.3f ml/s\n", flowRate);
    Serial.printf("   • volume:           %.2f L\n", volume);
    Serial.printf("   • total_ml:         %.2f ml/L\n", totalMl);
    Serial.printf("   • kp:               %.2f\n", kp);
    Serial.printf("   • ec_setpoint:      %.0f µS/cm\n", setpoint);
    Serial.printf("   • tolerance:        %.0f µS/cm\n", ecTolerance);
    Serial.printf("   • auto_enabled:     %s\n", autoEnabled ? "true" : "false");
    Serial.printf("   • intervalo_auto_ec: %d segundos\n", interval);
    Serial.println("❌ Erro ao salvar EC_CONFIG no NVS");
    Serial.println("╚════════════════════════════════════════════════════╝\n");
}

// ✅ Carregar proporções nutricionais do NVS
void HydroControl::loadNutrientProportions() {
    Serial.println("\n📂 Carregando proporções nutricionais do NVS...");
    
    // Carregar número de nutrientes ativos
    int32_t count = 0;
    PreferencesManager::loadConfigInt("nut_count", count);
    
    if (count <= 0 || count > 16) {
        Serial.println("   ℹ️  Nenhuma proporção nutricional salva no NVS");
        return;
    }
    
    activeNutrientsCount = 0;
    totalMlPerLiter = 0.0;
    
    // Primeiro passo: calcular totalMlPerLiter
    for (int i = 0; i < count; i++) {
        String key = "nut_" + String(i) + "_ml";
        float mlPerLiter = 0.0;
        if (PreferencesManager::loadConfigFloat(key, mlPerLiter)) {
            if (mlPerLiter > 0.0) {
                totalMlPerLiter += mlPerLiter;
            }
        }
    }
    
    Serial.printf("   Total ml/L: %.2f\n", totalMlPerLiter);
    
    if (totalMlPerLiter <= 0.0) {
        Serial.println("   ⚠️  Total ml/L é zero - proporções não podem ser carregadas");
        return;
    }
    
    // Segundo passo: carregar cada nutriente e calcular proporções
    for (int i = 0; i < count && activeNutrientsCount < 16; i++) {
        String nameKey = "nut_" + String(i) + "_name";
        String relayKey = "nut_" + String(i) + "_relay";
        String mlKey = "nut_" + String(i) + "_ml";
        String qKey = "nut_" + String(i) + "_q";
        
        String name;
        int32_t relayNumber = 0;
        float mlPerLiter = 0.0;
        float flowRate = 0.0;
        
        if (!PreferencesManager::loadConfig(nameKey, name)) continue;
        if (!PreferencesManager::loadConfigInt(relayKey, relayNumber)) continue;
        if (!PreferencesManager::loadConfigFloat(mlKey, mlPerLiter)) continue;
        PreferencesManager::loadConfigFloat(qKey, flowRate);
        
        if (mlPerLiter <= 0.0) continue;
        
        int relay = relayNumber - 1;  // Converter para índice 0-15
        if (relay < 0 || relay >= NUM_RELAYS) continue;
        
        // Calcular proporção
        float proportion = mlPerLiter / totalMlPerLiter;
        
        dynamicProportions[activeNutrientsCount].name = name;
        dynamicProportions[activeNutrientsCount].relay = relay;
        dynamicProportions[activeNutrientsCount].mlPerLiter = mlPerLiter;
        dynamicProportions[activeNutrientsCount].flowRate = flowRate > 0.0f ? flowRate : 0.0f;
        dynamicProportions[activeNutrientsCount].proportion = proportion;
        dynamicProportions[activeNutrientsCount].active = true;
        
        Serial.printf("   ✅ %s: %.2f ml/L (%.1f%%) q=%.3f ml/s → Relé %d\n",
            name.c_str(), mlPerLiter, proportion * 100, dynamicProportions[activeNutrientsCount].flowRate, relayNumber);
        
        activeNutrientsCount++;
    }
    
    Serial.printf("✅ %d proporções nutricionais carregadas do NVS\n", activeNutrientsCount);
}

float HydroControl::nutrientFlowRateMlPerSec(int idx) const {
    if (idx >= 0 && idx < activeNutrientsCount && dynamicProportions[idx].flowRate > 0.01f) {
        return dynamicProportions[idx].flowRate;
    }
    return 0.0f;
}

float HydroControl::getFlowRateMlPerSecForRelay(int relay) const {
    if (relay < 0 || relay >= NUM_RELAYS) {
        return 0.0f;
    }
    for (int i = 0; i < activeNutrientsCount; i++) {
        if (dynamicProportions[i].active && dynamicProportions[i].relay == relay &&
            dynamicProportions[i].flowRate > 0.01f) {
            return dynamicProportions[i].flowRate;
        }
    }
    if (relay >= 0 && relay < 6 && pumpFlowGhostMlPerSec[relay] > 0.01f) {
        return pumpFlowGhostMlPerSec[relay];
    }
    if (relay == relayPhUp && flowRatePhUp > 0.01f) {
        return flowRatePhUp;
    }
    if (relay == relayPhDown && flowRatePhDown > 0.01f) {
        return flowRatePhDown;
    }
    return 0.0f;
}

void HydroControl::parkPumpLeftRecipe(int relay, const char* name, float flowMlPerSec) {
    if (relay < 0 || relay >= 6) {
        return;
    }
    if (name && name[0] && strncmp(name, "pump_r", 6) != 0) {
        strncpy(pumpNameGhost_[relay], name, sizeof(pumpNameGhost_[relay]) - 1);
        pumpNameGhost_[relay][sizeof(pumpNameGhost_[relay]) - 1] = '\0';
        PreferencesManager::saveConfig(String("pump_name_r") + String(relay),
                                       String(pumpNameGhost_[relay]));
    }
    if (flowMlPerSec > 0.01f && isfinite(flowMlPerSec)) {
        pumpFlowGhostMlPerSec[relay] = roundf(flowMlPerSec * 1000.0f) / 1000.0f;
        savePumpFlowGhost(relay);
    }
}

void HydroControl::loadPumpFlowGhosts() {
    for (int r = 0; r < 6; r++) {
        const String key = "pump_flow_r" + String(r);
        float q = 0.0f;
        if (PreferencesManager::loadConfigFloat(key, q) && q > 0.01f) {
            pumpFlowGhostMlPerSec[r] = q;
        }
        String nm;
        if (PreferencesManager::loadConfig(String("pump_name_r") + String(r), nm) && nm.length() > 0) {
            strncpy(pumpNameGhost_[r], nm.c_str(), sizeof(pumpNameGhost_[r]) - 1);
            pumpNameGhost_[r][sizeof(pumpNameGhost_[r]) - 1] = '\0';
        }
    }
    float qUp = 0.0f;
    float qDown = 0.0f;
    if (PreferencesManager::loadConfigFloat("ph_flow_up", qUp) && qUp > 0.01f) {
        flowRatePhUp = qUp;
    }
    if (PreferencesManager::loadConfigFloat("ph_flow_down", qDown) && qDown > 0.01f) {
        flowRatePhDown = qDown;
    }
}

void HydroControl::savePumpFlowGhost(int relay) {
    if (relay < 0 || relay >= 6) {
        return;
    }
    const String key = "pump_flow_r" + String(relay);
    PreferencesManager::saveConfigFloat(key, pumpFlowGhostMlPerSec[relay]);
}

void HydroControl::savePhFlowRatesToNVS() {
    PreferencesManager::saveConfigFloat("ph_flow_up", flowRatePhUp);
    PreferencesManager::saveConfigFloat("ph_flow_down", flowRatePhDown);
}

static float roundFlowMlPerSec(float v) {
    return roundf(v * 1000.0f) / 1000.0f;
}

int HydroControl::applyPumpFlowCalib(int relay, float flowMlPerSec) {
    if (relay < 0 || relay >= 6 || !(flowMlPerSec > 0.01f) || !isfinite(flowMlPerSec)) {
        return 0;
    }
    flowMlPerSec = roundFlowMlPerSec(flowMlPerSec);

    if (relayPhUp >= 0 && relay == relayPhUp) {
        flowRatePhUp = flowMlPerSec;
        setPhPumpConfig(relayPhUp, relayPhDown, flowRatePhUp, flowRatePhDown,
                        mlPerPhUnitAcid, mlPerPhUnitBase);
        savePhFlowRatesToNVS();
        Serial.printf("[PUMP CALIB] pH Up R%d q=%.4f ml/s\n", relay + 1, flowMlPerSec);
        return 2;
    }
    if (relayPhDown >= 0 && relay == relayPhDown) {
        flowRatePhDown = flowMlPerSec;
        setPhPumpConfig(relayPhUp, relayPhDown, flowRatePhUp, flowRatePhDown,
                        mlPerPhUnitAcid, mlPerPhUnitBase);
        savePhFlowRatesToNVS();
        Serial.printf("[PUMP CALIB] pH Down R%d q=%.4f ml/s\n", relay + 1, flowMlPerSec);
        return 2;
    }

    for (int i = 0; i < activeNutrientsCount; i++) {
        if (dynamicProportions[i].active && dynamicProportions[i].relay == relay) {
            dynamicProportions[i].flowRate = flowMlPerSec;
            saveNutrientProportions();
            pumpFlowGhostMlPerSec[relay] = 0.0f;
            savePumpFlowGhost(relay);
            Serial.printf("[PUMP CALIB] nutrient %s R%d q=%.4f ml/s\n",
                          dynamicProportions[i].name.c_str(), relay + 1, flowMlPerSec);
            return 1;
        }
    }

    pumpFlowGhostMlPerSec[relay] = flowMlPerSec;
    savePumpFlowGhost(relay);
    Serial.printf("[PUMP CALIB] ghost R%d q=%.4f ml/s\n", relay + 1, flowMlPerSec);
    return 1;
}

bool HydroControl::buildNutrientsJsonForCloud(String& out) const {
    DynamicJsonDocument doc(1536);
    JsonArray arr = doc.to<JsonArray>();
    bool usedRelay[6] = {false, false, false, false, false, false};

    for (int i = 0; i < activeNutrientsCount; i++) {
        if (!dynamicProportions[i].active) {
            continue;
        }
        const int relay = dynamicProportions[i].relay;
        if (relay < 0 || relay >= 6) {
            continue;
        }
        JsonObject o = arr.createNestedObject();
        o["name"] = dynamicProportions[i].name;
        o["relay"] = relay;
        o["mlPerLiter"] = dynamicProportions[i].mlPerLiter;
        o["active"] = true;
        if (dynamicProportions[i].flowRate > 0.01f) {
            o["flowRate"] = roundFlowMlPerSec(dynamicProportions[i].flowRate);
        }
        usedRelay[relay] = true;
    }

    for (int r = 0; r < 6; r++) {
        if (usedRelay[r] || r == relayPhUp || r == relayPhDown) {
            continue;
        }
        const bool hasName = pumpNameGhost_[r][0] != '\0' &&
                             strncmp(pumpNameGhost_[r], "pump_r", 6) != 0;
        const bool hasFlow = pumpFlowGhostMlPerSec[r] > 0.01f;
        if (!hasName && !hasFlow) {
            continue;
        }
        JsonObject o = arr.createNestedObject();
        if (hasName) {
            o["name"] = pumpNameGhost_[r];
        } else {
            char nm[16];
            snprintf(nm, sizeof(nm), "Bomba %d", r + 1);
            o["name"] = nm;
        }
        o["relay"] = r;
        o["mlPerLiter"] = 0;
        o["active"] = false;
        if (hasFlow) {
            o["flowRate"] = roundFlowMlPerSec(pumpFlowGhostMlPerSec[r]);
        }
    }

    out = "";
    serializeJson(arr, out);
    return out.length() > 2;
}

// ✅ Implementação dos setters com persistência automática
void HydroControl::setECSetpoint(float setpoint, bool saveToNVS) {
    ecSetpoint = setpoint;
    if (saveToNVS) {
        saveECControllerConfig();
    }
}

void HydroControl::setECTolerance(float tolerance, bool saveToNVS) {
    ecTolerance = tolerance > 0 ? tolerance : 50.0f;
    if (saveToNVS) {
        PreferencesManager::saveConfigFloat("ec_tolerance", ecTolerance);
    }
}

void HydroControl::setAutoECEnabled(bool enabled, bool saveToNVS) {
    if (!enabled) {
        if (isAutoEcCycleActive()) {
            autoECGracefulStopPending = true;
            Serial.println(
                "⏸️ [AUTO EC] Desativado — a concluir secuencia proporcional/recirc em curso");
        } else {
            autoECGracefulStopPending = false;
        }
    } else {
        autoECGracefulStopPending = false;
    }
    autoECEnabled = enabled;
    if (saveToNVS) {
        saveECControllerConfig();
    }
}

void HydroControl::setAutoECInterval(int intervalSeconds, bool saveToNVS) {
    if (intervalSeconds > 0 && intervalSeconds != autoECIntervalSeconds) {
        lastECCheckAtMs = millis();
    }
    autoECIntervalSeconds = intervalSeconds;
    if (saveToNVS) {
        saveECControllerConfig();
    }
}

static float clampEcAggressiveness(float fraction) {
    if (fraction < 0.05f) return 0.05f;
    if (fraction > 1.0f) return 1.0f;
    return fraction;
}

void HydroControl::setMaxStepEcFraction(float fraction) {
    const float next = clampEcAggressiveness(fraction);
    if (fabsf(next - ecAggressiveness) < 0.0001f) {
        return;
    }
    ecAggressiveness = next;
    PreferencesManager::saveConfigFloat("ec_maxStep", ecAggressiveness);
}

void HydroControl::setEcPulseDosing(float pulseMl, float pulseGapSec, bool saveToNVS) {
    float ml = pulseMl;
    if (ml < 0.05f) ml = 0.05f;
    if (ml > 50.0f) ml = 50.0f;
    float gap = pulseGapSec;
    if (gap < 0.0f) gap = 0.0f;
    if (gap > 120.0f) gap = 120.0f;
    if (fabsf(ecPulseMl - ml) < 0.0001f && fabsf(ecPulseGapSec - gap) < 0.0001f) {
        return;
    }
    ecPulseMl = ml;
    ecPulseGapSec = gap;
    if (!saveToNVS) {
        return;
    }
    PreferencesManager::saveConfigFloat("ec_pulseMl", ecPulseMl);
    PreferencesManager::saveConfigFloat("ec_pulseGap", ecPulseGapSec);
    Serial.printf("[EC CONFIG] pulso %.2f ml / %.2fs guardado en NVS\n", ecPulseMl, ecPulseGapSec);
}

void HydroControl::setPhPulseDosing(float pulseMl, float pulseGapSec, bool saveToNVS) {
    float ml = pulseMl;
    if (ml < 0.05f) ml = 0.05f;
    if (ml > 50.0f) ml = 50.0f;
    float gap = pulseGapSec;
    if (gap < 0.0f) gap = 0.0f;
    if (gap > 120.0f) gap = 120.0f;
    if (fabsf(phPulseMl - ml) < 0.0001f && fabsf(phPulseGapSec - gap) < 0.0001f) {
        return;
    }
    phPulseMl = ml;
    phPulseGapSec = gap;
    if (!saveToNVS) {
        return;
    }
    PreferencesManager::saveConfigFloat("ph_pulseMl", phPulseMl);
    PreferencesManager::saveConfigFloat("ph_pulseGap", phPulseGapSec);
    Serial.printf("[PH CONFIG] pulso %.2f ml / %.2fs guardado en NVS\n", phPulseMl, phPulseGapSec);
}

void HydroControl::setConsumoEc24hEnabled(bool enabled) {
    if (consumoEc24hEnabled == enabled) {
        return;
    }
    if (enabled && !consumoEc24hEnabled) {
        consumoEc24hT0 = ec;
        consumoEc24hStartMs = millis();
        consumoEc24hWindowOpen = ecValid;
        consumoEc24hHungerPending = false;
        consumoEc24hDilutePending = false;
        Serial.printf("📅 [CONSUMO EC 24h] ON — t0=%.0f µS/cm\n", consumoEc24hT0);
    }
    if (!enabled && consumoEc24hEnabled) {
        consumoEc24hWindowOpen = false;
        consumoEc24hHungerPending = false;
        consumoEc24hDilutePending = false;
        Serial.println("📅 [CONSUMO EC 24h] OFF");
    }
    consumoEc24hEnabled = enabled;
    PreferencesManager::saveConfigInt("ec_cons24", enabled ? 1 : 0);
}

void HydroControl::setConsumoPh24hEnabled(bool enabled) {
    if (consumoPh24hEnabled == enabled) {
        return;
    }
    if (enabled && !consumoPh24hEnabled) {
        consumoPh24hT0 = pH;
        consumoPh24hStartMs = millis();
        consumoPh24hWindowOpen = phValid;
        consumoPh24hForcePending = false;
        Serial.printf("📅 [CONSUMO pH 24h] ON — t0=%.2f\n", consumoPh24hT0);
    }
    if (!enabled && consumoPh24hEnabled) {
        consumoPh24hWindowOpen = false;
        consumoPh24hForcePending = false;
        Serial.println("📅 [CONSUMO pH 24h] OFF");
    }
    consumoPh24hEnabled = enabled;
    PreferencesManager::saveConfigInt("ph_cons24", enabled ? 1 : 0);
}

void HydroControl::tickConsumoEcWindow() {
    if (!consumoEc24hEnabled || !autoECEnabled || !ecValid) {
        return;
    }
    if (!consumoEc24hWindowOpen) {
        consumoEc24hT0 = ec;
        consumoEc24hStartMs = millis();
        consumoEc24hWindowOpen = true;
        return;
    }
    if ((millis() - consumoEc24hStartMs) < CONSUMO_24H_MS) {
        return;
    }
    const float deltaEc = consumoEc24hT0 - ec;
    consumoEc24hDelta_ = ec - consumoEc24hT0;
    consumoEc24hDeltaValid_ = isfinite(consumoEc24hDelta_);
    Serial.printf("📅 [CONSUMO EC 24h] fim janela Δ=%.0f (t0=%.0f now=%.0f)\n",
                  deltaEc, consumoEc24hT0, ec);
    if (deltaEc > ecTolerance) {
        consumoEc24hHungerPending = true;
        Serial.println("📅 [CONSUMO EC 24h] fome — nutrientes de período");
    } else if (deltaEc < -ecTolerance) {
        consumoEc24hDilutePending = true;
        Serial.println("📅 [CONSUMO EC 24h] EC subiu — validar diluição");
    }
    consumoEc24hT0 = ec;
    consumoEc24hStartMs = millis();
}

void HydroControl::tickConsumoPhWindow() {
    if (!consumoPh24hEnabled || !autoPHEnabled || !phValid) {
        return;
    }
    if (!consumoPh24hWindowOpen) {
        consumoPh24hT0 = pH;
        consumoPh24hStartMs = millis();
        consumoPh24hWindowOpen = true;
        return;
    }
    if ((millis() - consumoPh24hStartMs) < CONSUMO_24H_MS) {
        return;
    }
    const float deltaPh = pH - consumoPh24hT0;
    consumoPh24hDelta_ = deltaPh;
    consumoPh24hDeltaValid_ = isfinite(consumoPh24hDelta_);
    Serial.printf("📅 [CONSUMO pH 24h] fim janela Δ=%.2f (t0=%.2f now=%.2f)\n",
                  deltaPh, consumoPh24hT0, pH);
    if (fabsf(deltaPh) > phTolerance) {
        consumoPh24hForcePending = true;
        if (deltaPh > 0) {
            Serial.println("📅 [CONSUMO pH 24h] pH subiu — Down");
        } else {
            Serial.println("📅 [CONSUMO pH 24h] pH desceu — Up");
        }
    }
    consumoPh24hT0 = pH;
    consumoPh24hStartMs = millis();
}

void HydroControl::setTempoRecirculacaoSeconds(unsigned long seconds) {
    tempoRecirculacaoSeconds = seconds > 0 ? seconds : 60;
    PreferencesManager::saveConfigInt("ec_tempoRecirc", (int32_t)tempoRecirculacaoSeconds);
}

void HydroControl::setNutrientDoseCallback(NutrientDoseCallback cb, void* userData) {
    nutrientDoseCallback = cb;
    nutrientDoseCallbackUserData = userData;
}

void HydroControl::setEcOperationSyncCallback(EcOperationSyncCallback cb, void* userData) {
    ecOperationSyncCallback = cb;
    ecOperationSyncCallbackUserData = userData;
}

void HydroControl::setPhysicalRecircCallback(PhysicalRecircCallback cb, void* userData) {
    physicalRecircCallback = cb;
    physicalRecircCallbackUserData = userData;
}

void HydroControl::setCirculationMixOkCallback(CirculationMixOkCallback cb, void* userData) {
    circulationMixOkCallback = cb;
    circulationMixOkCallbackUserData = userData;
}

void HydroControl::setCirculationMixStatusCallback(CirculationMixStatusCallback cb, void* userData) {
    circulationMixStatusCallback = cb;
    circulationMixStatusCallbackUserData = userData;
}

void HydroControl::setEcMetricCallback(EcMetricCallback cb, void* userData) {
    ecMetricCallback = cb;
    ecMetricCallbackUserData = userData;
}

void HydroControl::setPhMetricCallback(PhMetricCallback cb, void* userData) {
    phMetricCallback = cb;
    phMetricCallbackUserData = userData;
}

void HydroControl::emitEcControllerMetric(bool adjustmentNeeded, bool adjustmentApplied,
                                            float dosageMl, float dosageTimeSec, float ecError,
                                            const String& sequenceId) {
    if (!ecMetricCallback) {
        return;
    }
    EcControllerMetricEvent event = {};
    event.ecSetpoint = ecSetpoint;
    event.ecActual = ec;
    event.ecError = ecError;
    event.kValue = ecController.getKValue();
    event.dosageMl = dosageMl;
    event.dosageTimeSeconds = dosageTimeSec;
    event.baseDose = ecController.getBaseDose();
    float qSum = 0.0f;
    int qCount = 0;
    for (int i = 0; i < activeNutrientsCount; i++) {
        if (dynamicProportions[i].active && dynamicProportions[i].flowRate > 0.01f) {
            qSum += dynamicProportions[i].flowRate;
            qCount++;
        }
    }
    event.flowRate = qCount > 0 ? (qSum / qCount) : 0.0f;
    event.volume = ecController.getVolume();
    event.totalMl = ecController.getTotalMl();
    event.kp = ecController.getKp();
    event.autoEnabled = autoECEnabled;
    event.adjustmentNeeded = adjustmentNeeded;
    event.adjustmentApplied = adjustmentApplied;
    sequenceId.toCharArray(event.sequenceId, sizeof(event.sequenceId));
    ecMetricCallback(&event, ecMetricCallbackUserData);
}

void HydroControl::emitPhControllerMetric(bool adjustmentNeeded, bool adjustmentApplied,
                                            PhCorrectionPath path, const PhDosePlan* plan,
                                            const String& sequenceId) {
    if (!phMetricCallback) {
        return;
    }
    PhControllerMetricEvent event = {};
    event.phSetpoint = phSetpoint;
    event.phBefore = pH;
    event.errorH = AdaptivePHController::errorH(phSetpoint, pH);
    if (!isfinite(event.errorH)) {
        const float linearErr = phSetpoint - pH;
        event.errorH = isfinite(linearErr) ? linearErr * 1e-6f : 0.0f;
    }
    event.kAcid = adaptivePhController.getKAcid();
    event.kBase = adaptivePhController.getKBase();
    event.aggressiveness = phAggressiveness;
    event.autoEnabled = autoPHEnabled;
    event.adjustmentNeeded = adjustmentNeeded;
    event.adjustmentApplied = adjustmentApplied;
    if (path == PH_PATH_BASE) {
        strncpy(event.direction, "up", sizeof(event.direction) - 1);
    } else if (path == PH_PATH_ACID) {
        strncpy(event.direction, "down", sizeof(event.direction) - 1);
    }
    if (plan != nullptr) {
        event.kUsed = plan->kUsed;
        event.doseIdealMl = plan->doseIdealMl;
        event.doseRealMl = plan->doseRealMl;
        event.dosageTimeSeconds = plan->durationSec;
        const float doseCap = 9999999.0f;
        if (event.doseIdealMl > doseCap) event.doseIdealMl = doseCap;
        if (event.doseRealMl > doseCap) event.doseRealMl = doseCap;
    }
    sequenceId.toCharArray(event.sequenceId, sizeof(event.sequenceId));
    phMetricCallback(&event, phMetricCallbackUserData);
}

void HydroControl::learnEcGainAfterSequence() {
    if (!ecGainLearnPending) {
        return;
    }
    ecGainLearnPending = false;
    const float ml = lastSequenceTotalMl;
    const float deltaEc = ec - ecAtLastSequenceStart;
    const float alpha = phGainAlpha > 0.05f ? phGainAlpha : 0.2f;
    const bool learned = ecController.updateGainAfterDose(deltaEc, ml, alpha);
    if (learned) {
        saveECControllerConfig();
        if (ecGainLearnedCallback) {
            ecGainLearnedCallback(ecGainLearnedCallbackUserData);
        }
    } else {
        Serial.printf("ℹ️ [EC k] sem update (ΔEC=%.1f ml=%.3f) — receta segue\n",
            deltaEc, ml);
    }
}

void HydroControl::notifyEcOperationChanged() {
    StatePersistenceManager::saveEcPhBootSnapshot(
        getEcOperationStateName(), getPhOperationStateName(), false);
    if (ecOperationSyncCallback) {
        ecOperationSyncCallback(ecOperationSyncCallbackUserData);
    }
}

void HydroControl::notifyPhysicalRecirc(bool starting, const char* domain) {
    if (physicalRecircCallback) {
        physicalRecircCallback(starting, domain, physicalRecircCallbackUserData);
    }
}

void HydroControl::emitNutrientDoseEvent(const SimpleNutrient& nutrient) {
    if (!nutrientDoseCallback) {
        return;
    }
    NutrientDoseEvent event = {};
    currentSequenceId.toCharArray(event.sequenceId, sizeof(event.sequenceId));
    nutrient.name.toCharArray(event.nutrientName, sizeof(event.nutrientName));
    event.relayNumber = nutrient.relay;
    event.dosageMl = nutrient.dosageML;
    event.dosageTimeSeconds = nutrient.durationMs / 1000.0f;
    event.ecBefore = ecAtLastSequenceStart;
    event.ecSetpoint = ecSetpointAtLastSequence;
    event.source = currentDoseSource ? currentDoseSource : "auto_ec";
    nutrientDoseCallback(&event, nutrientDoseCallbackUserData);
}

int HydroControl::computeEcOperationRemainingSec() const {
    if (dilutionState != DILUTION_IDLE) {
        const unsigned long elapsedMs = millis() - dilutionStateStartMs;
        if (dilutionState == DILUTION_WAIT_DRAIN_ACK || dilutionState == DILUTION_WAIT_FILL_ACK) {
            if (dilutionAckDeadlineMs > millis()) {
                return (int)((dilutionAckDeadlineMs - millis()) / 1000UL);
            }
            return 0;
        }
        if (dilutionState == DILUTION_DRAINING) {
            if (dilutionFillFlowLps > 0.0f && dilutionTargetL > dilutionProgressL) {
                const float remL = dilutionTargetL - dilutionProgressL;
                return (int)ceilf(remL / dilutionFillFlowLps);
            }
            return 0;
        }
        if (dilutionState == DILUTION_FILLING) {
            if (dilutionFillDurationMs > elapsedMs) {
                return (int)((dilutionFillDurationMs - elapsedMs) / 1000UL);
            }
            return 0;
        }
        if (dilutionState == DILUTION_RECIRCULATING) {
            const long rem = (long)tempoRecirculacaoSeconds - (long)(elapsedMs / 1000UL);
            return rem > 0 ? (int)rem : 0;
        }
    }
    if (currentState == IDLE) {
        return 0;
    }
    unsigned long elapsedMs = millis() - stateStartTime;
    if (currentState == WAITING) {
        long rem = (long)intervalSeconds - (long)(elapsedMs / 1000UL);
        return rem > 0 ? (int)rem : 0;
    }
    if (currentState == RECIRCULATING) {
        long rem = (long)tempoRecirculacaoSeconds - (long)(elapsedMs / 1000UL);
        return rem > 0 ? (int)rem : 0;
    }
    if (currentState == PULSE_GAP) {
        long rem = (long)(ecPulseGapSec * 1000.0f - (float)elapsedMs) / 1000L;
        return rem > 0 ? (int)rem : 0;
    }
    if (currentState == DOSING && currentNutrientIndex < totalNutrients) {
        long rem = (long)(pulseOnDurationMs - elapsedMs) / 1000L;
        return rem > 0 ? (int)rem : 0;
    }
    return 0;
}

const char* HydroControl::getEcOperationStateName() const {
    if (dilutionState == DILUTION_WAIT_DRAIN_ACK) {
        return "diluting_draining";
    }
    if (dilutionState == DILUTION_DRAINING) {
        return "diluting_draining";
    }
    if (dilutionState == DILUTION_WAIT_FILL_ACK) {
        return "diluting_filling";
    }
    if (dilutionState == DILUTION_FILLING) {
        return "diluting_filling";
    }
    if (dilutionState == DILUTION_RECIRCULATING) {
        return "recirculating";
    }
    switch (currentState) {
        case DOSING:
        case PULSE_GAP:
        case WAITING:
            // WAITING / PULSE_GAP — mesma secuencia; UI só mostra "Dosando"
            return "dosing";
        case RECIRCULATING:
            return "recirculating";
        case IDLE:
        default: {
            if (!autoECEnabled) {
                return "idle";
            }
            if (getEcNextCheckInSec() > 0) {
                return "ec_check_pending";
            }
            return "idle";
        }
    }
}

int HydroControl::getEcOperationRemainingSec() const {
    return computeEcOperationRemainingSec();
}

namespace {
int estimatePulsedDoseSec(float remainingMl, float pulseMl, float pulseGapSec, float flowMlPerS) {
    if (remainingMl <= 0.001f || flowMlPerS < 0.01f) {
        return 0;
    }
    float chunk = pulseMl;
    if (chunk < 0.05f) {
        chunk = 0.05f;
    }
    const int pulses = (int)ceilf(remainingMl / chunk);
    const float onSec = remainingMl / flowMlPerS;
    const float gapSec = (pulses > 1) ? (float)(pulses - 1) * pulseGapSec : 0.0f;
    return (int)ceilf(onSec + gapSec);
}
}  // namespace

int HydroControl::computeEcOperationCycleRemainingSec() const {
    // Diluição tem countdown de fase próprio — fora do ETA de dose.
    if (dilutionState != DILUTION_IDLE) {
        return 0;
    }
    if (currentState == IDLE) {
        return 0;
    }

    const unsigned long now = millis();
    const unsigned long elapsedMs = now - stateStartTime;
    int total = 0;

    if (currentState == RECIRCULATING) {
        const long rem = (long)tempoRecirculacaoSeconds - (long)(elapsedMs / 1000UL);
        return rem > 0 ? (int)rem : 0;
    }

    // Homogeneização completa ainda à frente.
    total += (int)tempoRecirculacaoSeconds;

    auto addNutrientFull = [&](int idx) {
        if (idx < 0 || idx >= totalNutrients) {
            return;
        }
        const SimpleNutrient& n = nutrients[idx];
        total += estimatePulsedDoseSec(n.dosageML, ecPulseMl, ecPulseGapSec, n.flowRateMlPerS);
    };

    if (currentState == WAITING) {
        long remWait = (long)intervalSeconds - (long)(elapsedMs / 1000UL);
        if (remWait > 0) {
            total += (int)remWait;
        }
        // currentNutrientIndex já aponta ao próximo nutriente.
        for (int i = currentNutrientIndex; i < totalNutrients; i++) {
            if (i > currentNutrientIndex) {
                total += intervalSeconds;
            }
            addNutrientFull(i);
        }
        return total;
    }

    // DOSING ou PULSE_GAP — nutriente atual em curso.
    if (currentNutrientIndex >= 0 && currentNutrientIndex < totalNutrients) {
        const SimpleNutrient& n = nutrients[currentNutrientIndex];
        float remMl = pulseRemainingMl;
        if (currentState == DOSING) {
            long remOn = (long)(pulseOnDurationMs - elapsedMs) / 1000L;
            if (remOn > 0) {
                total += (int)remOn;
            }
            remMl = pulseRemainingMl - pulseChunkMl;
            if (remMl < 0.0f) {
                remMl = 0.0f;
            }
            if (remMl > 0.001f && ecPulseGapSec > 0.0f) {
                total += (int)ceilf(ecPulseGapSec);
            }
        } else if (currentState == PULSE_GAP) {
            long remGap = (long)(ecPulseGapSec * 1000.0f - (float)elapsedMs) / 1000L;
            if (remGap > 0) {
                total += (int)remGap;
            }
        }
        total += estimatePulsedDoseSec(remMl, ecPulseMl, ecPulseGapSec, n.flowRateMlPerS);
    }

    for (int i = currentNutrientIndex + 1; i < totalNutrients; i++) {
        total += intervalSeconds;
        addNutrientFull(i);
    }

    return total > 0 ? total : 0;
}

int HydroControl::getEcOperationCycleRemainingSec() const {
    return computeEcOperationCycleRemainingSec();
}

int HydroControl::getEcNextCheckInSec() const {
    if (dilutionState != DILUTION_IDLE || currentState != IDLE) {
        return 0;
    }
    if (!autoECEnabled) {
        return 0;
    }
    unsigned long checkInterval = autoECIntervalSeconds > 0 ?
        (autoECIntervalSeconds * 1000UL) : EC_CHECK_INTERVAL;
    if (lastECCheckAtMs == 0) {
        return (int)(checkInterval / 1000UL);
    }
    unsigned long elapsed = millis() - lastECCheckAtMs;
    if (elapsed >= checkInterval) {
        return 0;
    }
    return (int)((checkInterval - elapsed) / 1000UL);
}

// ✅ Salvar proporções nutricionais no NVS
void HydroControl::saveNutrientProportions() {
    Serial.println("\n💾 Salvando proporções nutricionais no NVS...");
    
    // Salvar número de nutrientes ativos
    bool success = PreferencesManager::saveConfigInt("nut_count", activeNutrientsCount);
    
    if (!success) {
        Serial.println("❌ Erro ao salvar contador de nutrientes");
        return;
    }
    
    // Salvar cada nutriente
    for (int i = 0; i < activeNutrientsCount; i++) {
        String nameKey = "nut_" + String(i) + "_name";
        String relayKey = "nut_" + String(i) + "_relay";
        String mlKey = "nut_" + String(i) + "_ml";
        String qKey = "nut_" + String(i) + "_q";
        
        success &= PreferencesManager::saveConfig(nameKey, dynamicProportions[i].name);
        success &= PreferencesManager::saveConfigInt(relayKey, dynamicProportions[i].relay + 1);  // Salvar como 1-16
        success &= PreferencesManager::saveConfigFloat(mlKey, dynamicProportions[i].mlPerLiter);
        success &= PreferencesManager::saveConfigFloat(qKey, dynamicProportions[i].flowRate);
    }
    
    // Salvar totalMlPerLiter também
    success &= PreferencesManager::saveConfigFloat("nut_totalMl", totalMlPerLiter);
    
    if (success) {
        Serial.printf("✅ %d proporções nutricionais salvas no NVS\n", activeNutrientsCount);
    } else {
        Serial.println("❌ Erro ao salvar proporções nutricionais no NVS");
    }
}

// ===== Auto pH =====

void HydroControl::setPHTolerance(float tolerance, bool saveToNVS) {
    if (!(tolerance > 0.0f) || !isfinite(tolerance)) {
        return;
    }
    if (fabsf(tolerance - phTolerance) < 0.0001f) {
        return;
    }
    phTolerance = tolerance;
    if (!saveToNVS) {
        return;
    }
    PreferencesManager::saveConfigFloat("ph_tol", phTolerance);
    Serial.printf("[PH CONFIG] tolerancia %.2f guardada en NVS\n", phTolerance);
}

void HydroControl::setPhRecirculacaoSeconds(unsigned long seconds, bool saveToNVS) {
    const unsigned long next = seconds > 0 ? seconds : 60;
    if (next == phRecircSeconds) {
        return;
    }
    phRecircSeconds = next;
    if (!saveToNVS) {
        return;
    }
    PreferencesManager::saveConfigInt("ph_recirc", (int32_t)phRecircSeconds);
    Serial.printf("[PH CONFIG] recirculacion %lus guardada en NVS\n", phRecircSeconds);
}

void HydroControl::setPhPumpRelays(int relayUp, int relayDown) {
    if (relayPhUp == relayUp && relayPhDown == relayDown) {
        return;
    }
    relayPhUp = relayUp;
    relayPhDown = relayDown;
    PreferencesManager::saveConfigInt("ph_relayUp", relayPhUp);
    PreferencesManager::saveConfigInt("ph_relayDn", relayPhDown);
    Serial.printf("[PH CONFIG] reles up=%d down=%d guardados en NVS\n", relayPhUp, relayPhDown);
}

void HydroControl::setPHSetpoint(float setpoint, bool saveToNVS) {
    phSetpoint = setpoint;
    if (saveToNVS) {
        PreferencesManager::saveConfigFloat("ph_setpoint", setpoint);
    }
}

void HydroControl::setAutoPHEnabled(bool enabled, bool saveToNVS) {
    autoPHEnabled = enabled;
    if (!enabled && phAutoState != PH_IDLE) {
        if (phActiveRelay >= 0 && phActiveRelay < 8) {
            writeLocalPumpPin(phActiveRelay, false);
        }
        if (phAutoState == PH_RECIRCULATING) {
            notifyPhysicalRecirc(false, "ph");
        }
        phAutoState = PH_IDLE;
        phActiveRelay = -1;
        notifyPhOperationChanged();
    }
    if (saveToNVS) {
        PreferencesManager::saveConfigInt("ph_autoEnabled", enabled ? 1 : 0);
        Serial.printf("[PH CONFIG] auto %s guardado en NVS\n", enabled ? "ON" : "OFF");
    }
}

void HydroControl::setAutoPHInterval(int intervalSeconds, bool saveToNVS) {
    autoPHIntervalSeconds = intervalSeconds > 0 ? intervalSeconds : 300;
    if (saveToNVS) {
        PreferencesManager::saveConfigInt("ph_interval", autoPHIntervalSeconds);
    }
}

bool HydroControl::applyPhMlPerUnit(bool acid, float mlPerPh) {
    if (!isfinite(mlPerPh) || mlPerPh < 0.01f) {
        return false;
    }
    if (acid) {
        mlPerPhUnitAcid = mlPerPh;
        PreferencesManager::saveConfigFloat("ph_ml_acid", mlPerPh);
    } else {
        mlPerPhUnitBase = mlPerPh;
        PreferencesManager::saveConfigFloat("ph_ml_base", mlPerPh);
    }
    if (adaptivePhController.getValidLearningCycles() == 0) {
        adaptivePhController.setSeedFromMlPerPhUnit(phSetpoint, mlPerPhUnitAcid, mlPerPhUnitBase);
    }
    Serial.printf("[PH GANHO] %s %.2f ml/pH\n", acid ? "down" : "up", mlPerPh);
    return true;
}

void HydroControl::setPhPumpConfig(int relayUp, int relayDown, float flowUp, float flowDown,
                                     float mlPerUnitAcid, float mlPerUnitBase, bool saveToNVS) {
    const bool relaysMoved = relayPhUp != relayUp || relayPhDown != relayDown;
    // vazão ausente/0 na config remota não apaga a calibração local (nem inventa 1.0 ml/s)
    const float nextUp = flowUp > 0.01f ? flowUp : flowRatePhUp;
    const float nextDown = flowDown > 0.01f ? flowDown : flowRatePhDown;
    const float nextAcid = mlPerUnitAcid > 0 ? mlPerUnitAcid : 2.0f;
    const float nextBase = mlPerUnitBase > 0 ? mlPerUnitBase : 2.0f;
    const bool flowMoved = fabsf(nextUp - flowRatePhUp) >= 0.0001f
        || fabsf(nextDown - flowRatePhDown) >= 0.0001f;
    const bool mlMoved = fabsf(nextAcid - mlPerPhUnitAcid) >= 0.0001f
        || fabsf(nextBase - mlPerPhUnitBase) >= 0.0001f;
    relayPhUp = relayUp;
    relayPhDown = relayDown;
    flowRatePhUp = nextUp;
    flowRatePhDown = nextDown;
    mlPerPhUnitAcid = nextAcid;
    mlPerPhUnitBase = nextBase;
    if (adaptivePhController.getValidLearningCycles() == 0) {
        adaptivePhController.setSeedFromMlPerPhUnit(phSetpoint, mlPerPhUnitAcid, mlPerPhUnitBase);
    }
    if (!saveToNVS) {
        return;
    }
    if (relaysMoved) {
        PreferencesManager::saveConfigInt("ph_relayUp", relayPhUp);
        PreferencesManager::saveConfigInt("ph_relayDn", relayPhDown);
        Serial.printf("[PH CONFIG] reles up=%d down=%d guardados en NVS\n", relayPhUp, relayPhDown);
    }
    if (flowMoved) {
        savePhFlowRatesToNVS();
    }
    if (mlMoved) {
        PreferencesManager::saveConfigFloat("ph_ml_acid", mlPerPhUnitAcid);
        PreferencesManager::saveConfigFloat("ph_ml_base", mlPerPhUnitBase);
    }
}

void HydroControl::setPhAdaptiveConfig(float aggressiveness, float gainAlpha) {
    float next = aggressiveness >= 0.05f ? aggressiveness : 0.5f;
    if (next > 1.0f) next = 1.0f;
    if (fabsf(next - phAggressiveness) >= 0.0001f) {
        phAggressiveness = next;
        PreferencesManager::saveConfigFloat("ph_maxStep", phAggressiveness);
    }
    float nextAlpha = gainAlpha >= 0.05f ? gainAlpha : 0.2f;
    if (nextAlpha > 0.5f) nextAlpha = 0.5f;
    if (fabsf(nextAlpha - phGainAlpha) >= 0.0001f) {
        phGainAlpha = nextAlpha;
        PreferencesManager::saveConfigFloat("ph_gainA", phGainAlpha);
    }
}

void HydroControl::resetPhLearnedGains() {
    adaptivePhController.setSeedFromMlPerPhUnit(phSetpoint, mlPerPhUnitAcid, mlPerPhUnitBase);
    adaptivePhController.saveToNVS();
    phConsecutiveCorrections = 0;
}

void HydroControl::setPhDoseCallback(PhDoseCallback cb, void* userData) {
    phDoseCallback = cb;
    phDoseCallbackUserData = userData;
}

void HydroControl::setPhGainLearnedCallback(PhGainLearnedCallback cb, void* userData) {
    phGainLearnedCallback = cb;
    phGainLearnedCallbackUserData = userData;
}

void HydroControl::setEcGainLearnedCallback(EcGainLearnedCallback cb, void* userData) {
    ecGainLearnedCallback = cb;
    ecGainLearnedCallbackUserData = userData;
}

float HydroControl::getPhErrorH() const {
    return AdaptivePHController::errorH(phSetpoint, pH);
}

void HydroControl::setPhOperationSyncCallback(PhOperationSyncCallback cb, void* userData) {
    phOperationSyncCallback = cb;
    phOperationSyncCallbackUserData = userData;
}

void HydroControl::notifyPhOperationChanged() {
    StatePersistenceManager::saveEcPhBootSnapshot(
        getEcOperationStateName(), getPhOperationStateName(), false);
    if (phOperationSyncCallback) {
        phOperationSyncCallback(phOperationSyncCallbackUserData);
    }
}

static const char* kPhDoseLedgerKey = "ph_dose_open";
static const uint8_t kPhDoseLedgerMagic = 0xD2;
static const uint8_t kPhDoseLedgerVersion = 1;

void HydroControl::persistPhDoseLedger() {
    if (!phDoseLedgerOpen_) {
        return;
    }
    if (!PreferencesManager::saveConfigBlob(kPhDoseLedgerKey, &phDoseLedger_, sizeof(phDoseLedger_))) {
        Serial.println("[DOSE] no se pudo guardar el plan pH");
    }
}

void HydroControl::openPhDoseLedger() {
    memset(&phDoseLedger_, 0, sizeof(phDoseLedger_));
    phDoseLedger_.magic = kPhDoseLedgerMagic;
    phDoseLedger_.version = kPhDoseLedgerVersion;
    phDoseLedger_.open = 1;
    phDoseLedger_.phase = 0;
    phDoseLedger_.relay = (int8_t)phActiveRelay;
    phDoseLedger_.path = (int8_t)phActivePath;
    phDoseLedger_.plannedMl = phCycleMlApplied;
    phDoseLedger_.deliveredMl = 0.0f;
    phDoseLedgerOpen_ = true;
    const char* pathLabel = (phActivePath == PH_PATH_BASE) ? "pH+" : "pH-";
    Serial.printf("[DOSE] plan %s relé %d %.3fml\n", pathLabel, phActiveRelay + 1, phCycleMlApplied);
    persistPhDoseLedger();
}

void HydroControl::clearPhDoseLedger() {
    phDoseLedgerOpen_ = false;
    memset(&phDoseLedger_, 0, sizeof(phDoseLedger_));
    PreferencesManager::removeConfig(kPhDoseLedgerKey);
}

void HydroControl::notePhPulseDelivered(float chunkMl) {
    if (!phDoseLedgerOpen_ || chunkMl <= 0.0f) {
        return;
    }
    phDoseLedger_.deliveredMl += chunkMl;
    if (phDoseLedger_.deliveredMl > phDoseLedger_.plannedMl) {
        phDoseLedger_.deliveredMl = phDoseLedger_.plannedMl;
    }
    persistPhDoseLedger();
    const char* pathLabel = (phDoseLedger_.path == (int8_t)PH_PATH_BASE) ? "pH+" : "pH-";
    Serial.printf("[DOSE] pulso cerrado %s %.3f/%.3fml\n",
                  pathLabel, phDoseLedger_.deliveredMl, phDoseLedger_.plannedMl);
}

void HydroControl::markPhDoseRecircPhase() {
    if (!phDoseLedgerOpen_) {
        return;
    }
    phDoseLedger_.phase = 1;
    persistPhDoseLedger();
}

bool HydroControl::resumeInterruptedPhDose() {
    if (phAutoState != PH_IDLE || currentState != IDLE) {
        return false;
    }
    PhDoseLedger loaded;
    memset(&loaded, 0, sizeof(loaded));
    if (!PreferencesManager::loadConfigBlob(kPhDoseLedgerKey, &loaded, sizeof(loaded))) {
        return false;
    }
    if (loaded.magic != kPhDoseLedgerMagic || loaded.version != kPhDoseLedgerVersion ||
        loaded.open != 1 || loaded.plannedMl <= 0.001f) {
        clearPhDoseLedger();
        return false;
    }
    if (loaded.path != (int8_t)PH_PATH_BASE && loaded.path != (int8_t)PH_PATH_ACID) {
        clearPhDoseLedger();
        return false;
    }
    if (loaded.relay < 0 || loaded.relay >= 8) {
        clearPhDoseLedger();
        return false;
    }

    phDoseSkipLearn_ = true;
    phDoseLedger_ = loaded;
    phDoseLedgerOpen_ = true;
    phActiveRelay = loaded.relay;
    phActivePath = (PhCorrectionPath)loaded.path;
    phCycleMlApplied = loaded.plannedMl;
    const char* pathLabel = (phActivePath == PH_PATH_BASE) ? "pH+" : "pH-";
    const float flow = (phActivePath == PH_PATH_BASE) ? flowRatePhUp : flowRatePhDown;

    if (loaded.phase == 1) {
        phAutoState = PH_RECIRCULATING;
        phStateStartMs = millis();
        Serial.println("[DOSE] retoma solo la recirculacion pH");
        notifyPhysicalRecirc(true, "ph");
        notifyPhOperationChanged();
        return true;
    }

    const float remaining = loaded.plannedMl - loaded.deliveredMl;
    if (remaining <= 0.001f) {
        markPhDoseRecircPhase();
        phAutoState = PH_RECIRCULATING;
        phStateStartMs = millis();
        Serial.println("[DOSE] pH cerrado — retoma recirculacion");
        notifyPhysicalRecirc(true, "ph");
        notifyPhOperationChanged();
        return true;
    }
    if (flow < 0.01f) {
        Serial.printf("[DOSE] %s relé %d sin caudal — quedan %.3fml\n",
                      pathLabel, phActiveRelay + 1, remaining);
        return false;
    }

    phCycleMlApplied = remaining;
    Serial.printf("[DOSE] retoma %s relé %d falta=%.3fml\n",
                  pathLabel, phActiveRelay + 1, remaining);
    openPhDoseLedger();
    beginPhDosePulses(flow);
    return phAutoState != PH_IDLE;
}

void HydroControl::beginPhDosePulses(float flowMlPerS) {
    float q = flowMlPerS > 0.01f ? flowMlPerS : 1.0f;
    phPulseRemainingMl = phCycleMlApplied;
    phPulseIndex = 0;
    startPhPulseOn(q);
}

bool HydroControl::startPhPulseOn(float flowMlPerS) {
    float q = flowMlPerS > 0.01f ? flowMlPerS : 1.0f;
    if (phPulseRemainingMl <= 0.001f) {
        return false;
    }
    phPulseChunkMl = (phPulseRemainingMl < phPulseMl) ? phPulseRemainingMl : phPulseMl;
    phPulseOnDurationMs = (unsigned long)((phPulseChunkMl / q) * 1000.0f);
    if (phPulseOnDurationMs < 100UL) {
        phPulseOnDurationMs = 100UL;
    }
    phPulseIndex++;
    Serial.printf("💉 [PULSO pH] #%d chunk=%.3fml restante=%.3f ON=%lums Relé %d\n",
        phPulseIndex, phPulseChunkMl, phPulseRemainingMl - phPulseChunkMl,
        phPulseOnDurationMs, phActiveRelay + 1);
    if (phActiveRelay >= 0 && phActiveRelay < 8) {
        writeLocalPumpPin(phActiveRelay, true);
    }
    phAutoState = PH_DOSING;
    phStateStartMs = millis();
    notifyPhOperationChanged();
    return true;
}

void HydroControl::startPhAutoDosage(int relay, float durationSec, PhCorrectionPath path,
                                     float mlApplied, float hBefore, float phBefore) {
#if PH_PROTOTYPE_RELAX_GUARDS
    if (relay < 0 || relay >= 8 || durationSec < 0.1f) return;
#else
    if (relay < 0 || relay >= 8 || durationSec < 0.5f) return;
    if (currentState != IDLE) {
        Serial.println("⚠️ [AUTO PH] EC sequencial ativo — adiando dosagem pH");
        return;
    }
#endif
    if (phDoseLedgerOpen_) {
        Serial.println("[DOSE] plan pH abierto — no se calcula otra dosis");
        return;
    }
    const char* pathLabel = (path == PH_PATH_BASE) ? "pH+" : (path == PH_PATH_ACID) ? "pH-" : "pH";

    phActiveRelay = relay;
    phActivePath = path;
    phCycleHBefore = hBefore;
    phCyclePhBefore = phBefore;
    phCycleMlApplied = mlApplied;
    phCycleDurationSec = durationSec;
    phCycleDurationMs = (unsigned long)(durationSec * 1000.0f);
    if (phCycleDurationMs < 1000UL) {
        phCycleDurationMs = 1000UL;
    }
    phCurrentSequenceId = String(millis());
    phConsecutiveCorrections++;
    phStateStartMs = millis();

    const float flow = (path == PH_PATH_BASE) ? flowRatePhUp : flowRatePhDown;
    Serial.printf("🚀 [DOSAGEM pH] Iniciando: %s - %.3fml (pulsos %.2fml / gap %.2fs) - Relé %d\n",
        pathLabel, mlApplied, phPulseMl, phPulseGapSec, relay + 1);

    openPhDoseLedger();
    beginPhDosePulses(flow);
    Serial.printf("✅ [DOSAGEM pH] Ciclo iniciado: %.3f ml, relé %d\n", mlApplied, relay + 1);
}

void HydroControl::finishPhRecirculation() {
    notifyPhysicalRecirc(false, "ph");
    if (!phDoseSkipLearn_) {
        const float hAfter = AdaptivePHController::toH(pH);
        const bool kLearned = adaptivePhController.updateGainAfterDose(
            phActivePath, phCycleHBefore, hAfter, phCycleMlApplied, phGainAlpha);

        if (kLearned && phGainLearnedCallback) {
            phGainLearnedCallback(phGainLearnedCallbackUserData);
        }
    }
    phDoseSkipLearn_ = false;

    if (adaptivePhController.needsAdjustment(phSetpoint, pH, phTolerance)) {
        // ainda fora da banda — mantém contador consecutivo
    } else {
        phConsecutiveCorrections = 0;
    }

    phAutoState = PH_IDLE;
    phActiveRelay = -1;
    phActivePath = PH_PATH_NONE;
    phCycleDurationMs = 0;
    clearPhDoseLedger();
    lastPHCheck = millis();
    lastPHCheckAtMs = millis();
    Serial.println("✅ SEQUÊNCIA pH COMPLETA");
    notifyPhOperationChanged();
}

void HydroControl::emitPhDoseEvent() {
    if (!phDoseCallback) return;

    PhDoseEvent event = {};
    phCurrentSequenceId.toCharArray(event.sequenceId, sizeof(event.sequenceId));
    if (phActivePath == PH_PATH_BASE) {
        strncpy(event.direction, "up", sizeof(event.direction) - 1);
    } else if (phActivePath == PH_PATH_ACID) {
        strncpy(event.direction, "down", sizeof(event.direction) - 1);
    } else {
        strncpy(event.direction, "none", sizeof(event.direction) - 1);
    }
    event.relayNumber = phActiveRelay;
    event.dosageMl = phCycleMlApplied;
    event.dosageTimeSeconds = phCycleDurationSec;
    event.phBefore = phCyclePhBefore;
    event.phSetpoint = phSetpoint;
    event.kAcid = adaptivePhController.getKAcid();
    event.kBase = adaptivePhController.getKBase();
    event.errorH = AdaptivePHController::errorH(phSetpoint, phCyclePhBefore);
    event.source = "auto_ph";
    phDoseCallback(&event, phDoseCallbackUserData);
}

void HydroControl::processPhAutoState() {
    if (phAutoState == PH_IDLE) return;

    const unsigned long now = millis();
    const unsigned long elapsedMs = now - phStateStartMs;
    const float flow = (phActivePath == PH_PATH_BASE) ? flowRatePhUp : flowRatePhDown;

    if (phAutoState == PH_DOSING) {
        if (elapsedMs >= phPulseOnDurationMs) {
            if (phActiveRelay >= 0 && phActiveRelay < 8) {
                writeLocalPumpPin(phActiveRelay, false);
                Serial.printf("🔴 [PULSO pH] Relé %d OFF após %.3fs (chunk=%.3fml)\n",
                    phActiveRelay + 1, phPulseOnDurationMs / 1000.0, phPulseChunkMl);
            }
            phPulseRemainingMl -= phPulseChunkMl;
            if (phPulseRemainingMl < 0.0f) {
                phPulseRemainingMl = 0.0f;
            }
            notePhPulseDelivered(phPulseChunkMl);

            if (phPulseRemainingMl > 0.001f) {
                if (phPulseGapSec > 0.0f) {
                    phAutoState = PH_PULSE_GAP;
                    phStateStartMs = millis();
                    Serial.printf("⏳ [GAP pH] %.2fs até próximo pulso (restante=%.3fml)\n",
                        phPulseGapSec, phPulseRemainingMl);
                    notifyPhOperationChanged();
                } else {
                    startPhPulseOn(flow);
                }
            } else {
                emitPhDoseEvent();
                markPhDoseRecircPhase();
                phAutoState = PH_RECIRCULATING;
                phStateStartMs = now;
                Serial.printf("⏳ [RECIRC] Aguardando %lu s (tempo_recirculacao)...\n", phRecircSeconds);
                notifyPhysicalRecirc(true, "ph");
                notifyPhOperationChanged();
            }
        }
        return;
    }

    if (phAutoState == PH_PULSE_GAP) {
        const unsigned long gapMs = (unsigned long)(phPulseGapSec * 1000.0f);
        if (elapsedMs >= gapMs) {
            startPhPulseOn(flow);
        }
        return;
    }

    if (phAutoState == PH_RECIRCULATING) {
        if (elapsedMs >= phRecircSeconds * 1000UL) {
            Serial.println("✅ [RECIRC] Tempo de recirculação concluído");
            finishPhRecirculation();
        }
    }
}

void HydroControl::checkAutoPH() {
    if (!autoPHEnabled) {
        return;
    }
    if (!dosingArmed_) {
        return;
    }
    if (phAutoState != PH_IDLE) return;

    if (isAutoDosingPausedByInterlock()) {
        static unsigned long lastPhInterlockLog = 0;
        const unsigned long nowMs = millis();
        if (nowMs - lastPhInterlockLog >= 60000UL) {
            lastPhInterlockLog = nowMs;
            if (!tankLevelOk) {
                Serial.println("⚠️ [AUTO PH] Pausado — nível de água baixo (water_level_ok=false)");
            } else if (dilutionState != DILUTION_IDLE || tankProcedureHoldCount > 0) {
                Serial.println("⚠️ [AUTO PH] Pausado — diluição/script tanque P1 activo");
            } else {
                const uint8_t circ = getCirculationMixStatus();
                if (circ == 1) {
                    Serial.println("⚠️ [AUTO PH] Pausado — bomba de circulação não tipada");
                } else {
                    Serial.println("⚠️ [AUTO PH] Pausado — recirculação inactiva (bomba OFF)");
                }
            }
        }
        return;
    }

#if !PH_PROTOTYPE_RELAX_GUARDS
    if (currentState != IDLE) return;
#endif

    unsigned long now = millis();
    unsigned long checkInterval = autoPHIntervalSeconds > 0
        ? (autoPHIntervalSeconds * 1000UL) : 300000UL;
    if (now - lastPHCheck < checkInterval) return;

    lastPHCheck = now;
    lastPHCheckAtMs = now;

    tickConsumoPhWindow();

    float phForControl = pH;
#if !HIDRO_DEV_RELAX_SENSORS
    if (!isPhValidForTelemetry()) {
        static unsigned long lastInvalidPhLog = 0;
        const unsigned long t = millis();
        if (t - lastInvalidPhLog >= 60000) {
            lastInvalidPhLog = t;
            Serial.printf("⚠️ [AUTO PH] Lectura pH inválida o stale — omitiendo ciclo\n");
        }
        return;
    }
#else
    if (!isPhValidForTelemetry()) {
        return;
    }
#endif

    if (!adaptivePhController.needsAdjustment(phSetpoint, phForControl, phTolerance)
        && !consumoPh24hForcePending) {
        phConsecutiveCorrections = 0;
        emitPhControllerMetric(false, false, PH_PATH_NONE, nullptr, "");
        return;
    }
    consumoPh24hForcePending = false;

    const PhCorrectionPath path = adaptivePhController.selectPath(phSetpoint, phForControl, phTolerance);
    if (path == PH_PATH_NONE) {
        emitPhControllerMetric(true, false, PH_PATH_NONE, nullptr, "");
        return;
    }

    const float flow = path == PH_PATH_BASE ? flowRatePhUp : flowRatePhDown;
    if (!(flow > 0.01f)) {
        static unsigned long lastNoFlowLogMs = 0;
        const unsigned long nowMs = millis();
        if (lastNoFlowLogMs == 0 || nowMs - lastNoFlowLogMs > 60000UL) {
            lastNoFlowLogMs = nowMs;
            Serial.printf("❌ [AUTO PH] Bomba %s sem vazão calibrada (Calibragem) — Auto pH não dosa com 1.0 ml/s legado\n",
                          path == PH_PATH_BASE ? "pH+" : "pH-");
        }
        emitPhControllerMetric(true, false, path, nullptr, "");
        return;
    }
    const float mlPerL = path == PH_PATH_BASE ? mlPerPhUnitBase : mlPerPhUnitAcid;
    const float volumeL = ecController.getVolume();
    const bool commissioning = adaptivePhController.getValidLearningCycles() < 3;
    const PhDosePlan plan = adaptivePhController.planDose(
        phSetpoint, phForControl, phTolerance, phAggressiveness, flow, commissioning,
        volumeL, mlPerL);

    if (!plan.valid) {
        Serial.printf("💧 [AUTO PH] sem pulso: V=%.1f L  %.2f ml/L  u=%.3f ml  τ=%.2f s\n",
                      volumeL, mlPerL, plan.doseRealMl, plan.durationSec);
        emitPhControllerMetric(true, false, path, &plan, "");
        return;
    }

    const int relay = path == PH_PATH_BASE ? relayPhUp : relayPhDown;
    if (relay < 0 || relay > 7) {
        Serial.println("[PH AUTO] sin bomba asignada");
        return;
    }
    const float hBefore = AdaptivePHController::toH(phForControl);
    const float phError = phSetpoint - pH;

    Serial.println("\n🤖 === CONTROLE AUTOMÁTICO pH ===");
    Serial.printf("📊 pH Atual: %.2f\n", pH);
    Serial.printf("🎯 pH Setpoint: %.2f\n", phSetpoint);
    Serial.printf("⚡ Erro: %.2f\n", phError);
    Serial.printf("💧 u(t)=%.3f ml  (%.2f ml/L × %.1f L × |ΔpH| × A)\n",
                  plan.doseRealMl, mlPerL, volumeL);
    Serial.printf("⏱️ Tempo de dosagem: %.2f segundos\n", plan.durationSec);
    Serial.printf("⏱️  Tempo de dosagem: %.1f segundos\n", plan.durationSec);
    Serial.println("================================\n");

    startPhAutoDosage(relay, plan.durationSec, path, plan.doseRealMl, hBefore, pH);
    emitPhControllerMetric(true, true, path, &plan, phCurrentSequenceId);
}

const char* HydroControl::getPhOperationStateName() const {
    if (!autoPHEnabled && phAutoState == PH_IDLE) return "idle";
    switch (phAutoState) {
        case PH_DOSING:
        case PH_PULSE_GAP:
            return "dosing";
        case PH_RECIRCULATING: return "recirculating";
        case PH_IDLE:
        default:
            if (autoPHEnabled && getPhNextCheckInSec() > 0) return "ph_check_pending";
            return "idle";
    }
}

int HydroControl::computePhOperationRemainingSec() const {
    if (phAutoState == PH_IDLE) {
        return 0;
    }
    const unsigned long elapsedMs = millis() - phStateStartMs;
    if (phAutoState == PH_DOSING) {
        long rem = (long)(phPulseOnDurationMs - elapsedMs) / 1000L;
        return rem > 0 ? (int)rem : 0;
    }
    if (phAutoState == PH_PULSE_GAP) {
        long rem = (long)(phPulseGapSec * 1000.0f - (float)elapsedMs) / 1000L;
        return rem > 0 ? (int)rem : 0;
    }
    if (phAutoState == PH_RECIRCULATING) {
        long rem = (long)phRecircSeconds - (long)(elapsedMs / 1000UL);
        return rem > 0 ? (int)rem : 0;
    }
    return 0;
}

int HydroControl::getPhOperationRemainingSec() const {
    return computePhOperationRemainingSec();
}

int HydroControl::computePhOperationCycleRemainingSec() const {
    if (phAutoState == PH_IDLE) {
        return 0;
    }

    const unsigned long elapsedMs = millis() - phStateStartMs;
    int total = 0;

    if (phAutoState == PH_RECIRCULATING) {
        const long rem = (long)phRecircSeconds - (long)(elapsedMs / 1000UL);
        return rem > 0 ? (int)rem : 0;
    }

    total += (int)phRecircSeconds;

    const float flow = (phActivePath == PH_PATH_BASE) ? flowRatePhUp : flowRatePhDown;

    float remMl = phPulseRemainingMl;
    if (phAutoState == PH_DOSING) {
        long remOn = (long)(phPulseOnDurationMs - elapsedMs) / 1000L;
        if (remOn > 0) {
            total += (int)remOn;
        }
        remMl = phPulseRemainingMl - phPulseChunkMl;
        if (remMl < 0.0f) {
            remMl = 0.0f;
        }
        if (remMl > 0.001f && phPulseGapSec > 0.0f) {
            total += (int)ceilf(phPulseGapSec);
        }
    } else if (phAutoState == PH_PULSE_GAP) {
        long remGap = (long)(phPulseGapSec * 1000.0f - (float)elapsedMs) / 1000L;
        if (remGap > 0) {
            total += (int)remGap;
        }
    }

    total += estimatePulsedDoseSec(remMl, phPulseMl, phPulseGapSec, flow);
    return total > 0 ? total : 0;
}

int HydroControl::getPhOperationCycleRemainingSec() const {
    return computePhOperationCycleRemainingSec();
}

int HydroControl::getPhNextCheckInSec() const {
    if (!autoPHEnabled || phAutoState != PH_IDLE) return 0;
#if !PH_PROTOTYPE_RELAX_GUARDS
    if (currentState != IDLE) return 0;
#endif
    unsigned long checkInterval = autoPHIntervalSeconds > 0
        ? (autoPHIntervalSeconds * 1000UL) : 300000UL;
    if (lastPHCheckAtMs == 0) return (int)(checkInterval / 1000UL);
    unsigned long elapsed = millis() - lastPHCheckAtMs;
    if (elapsed >= checkInterval) return 0;
    return (int)((checkInterval - elapsed) / 1000UL);
}

namespace {
constexpr const char* EC_SENSOR_NVS_NS = "ec_sensor";
constexpr const char* EC_SENSOR_CAL_K_KEY = "cal_k";
}  // namespace

void HydroControl::loadEcCalibrationFromNVS() {
    if (!ecSensor) {
        return;
    }
    Preferences prefs;
    if (!prefs.begin(EC_SENSOR_NVS_NS, true)) {
        return;
    }
    const float k = prefs.getFloat(EC_SENSOR_CAL_K_KEY, TDS_CALIBRATION_FACTOR);
    prefs.end();
    if (k > 0.0f && k <= 10.0f) {
        ecSensor->setCalibrationFactor(k);
        Serial.printf("[EC] K cargado de NVS: %.4f\n", k);
    }
}

void HydroControl::saveEcCalibrationToNVS() {
    if (!ecSensor) {
        return;
    }
    Preferences prefs;
    if (!prefs.begin(EC_SENSOR_NVS_NS, false)) {
        Serial.println("[EC] Error abriendo NVS para guardar K");
        return;
    }
    const float k = ecSensor->calibrationFactor();
    const bool ok = prefs.putFloat(EC_SENSOR_CAL_K_KEY, k);
    prefs.end();
    if (ok) {
        Serial.printf("[EC] K guardado en NVS: %.4f\n", k);
    } else {
        Serial.println("[EC] Error guardando K en NVS");
    }
}

void HydroControl::saveTDSCalibration() {
    saveEcCalibrationToNVS();
}

bool HydroControl::calibrateTDS(float standardValue, float measuredValue) {
    if (!ecSensor) {
        return false;
    }
    const bool ok = ecSensor->calibrate(standardValue, measuredValue);
    if (ok) {
        saveEcCalibrationToNVS();
    }
    return ok;
}

bool HydroControl::calibrateTDSWithSolution1413() {
    if (!ecSensor) {
        return false;
    }
    const bool ok = ecSensor->calibrateWithSolution1413();
    if (ok) {
        saveEcCalibrationToNVS();
    }
    return ok;
}

void HydroControl::setTDSCalibrationFactor(float factor) {
    if (!ecSensor) {
        return;
    }
    ecSensor->setCalibrationFactor(factor);
    saveEcCalibrationToNVS();
}

void HydroControl::setTDSVRef(float vref) {
    if (!ecSensor) {
        return;
    }
    ecSensor->setFullScaleVolts(vref);
}

float HydroControl::getTDSCalibrationFactor() const {
    return ecSensor ? ecSensor->calibrationFactor() : TDS_CALIBRATION_FACTOR;
}

float HydroControl::getTDSVRef() const {
    return ecSensor ? ecSensor->fullScaleVolts() : TDS_VREF;
}

// ===== Diluição EC modo A =====

static void parseDilutionMateCsv(const String& csv, int* dst) {
    for (int i = 0; i < 3; ++i) {
        dst[i] = -1;
    }
    int n = 0;
    int acc = -1;
    bool inNum = false;
    for (unsigned i = 0; i <= csv.length() && n < 3; ++i) {
        const char c = i < csv.length() ? csv.charAt(i) : ',';
        if (c >= '0' && c <= '9') {
            if (!inNum) {
                acc = 0;
                inNum = true;
            }
            acc = acc * 10 + (c - '0');
        } else if (c == ',' || c == ' ') {
            if (inNum && acc >= 0 && acc <= 7) {
                dst[n++] = acc;
            }
            inNum = false;
            acc = -1;
        }
    }
}

static void formatDilutionMateCsv(const int* src, char* buf, size_t n) {
    int used = 0;
    buf[0] = '\0';
    for (int i = 0; i < 3; ++i) {
        if (src[i] < 0 || src[i] > 7) {
            continue;
        }
        char piece[4];
        snprintf(piece, sizeof(piece), used ? ",%d" : "%d", src[i]);
        if (strlen(buf) + strlen(piece) + 1 >= n) {
            break;
        }
        strcat(buf, piece);
        used++;
    }
}

void HydroControl::setDilutionAutoEnabled(bool enabled, bool saveToNVS) {
    dilutionAutoEnabled = enabled;
    if (!enabled && dilutionState != DILUTION_IDLE) {
        finishDilutionSequence(false);
    }
    if (saveToNVS) {
        PreferencesManager::saveConfigInt("dil_auto", enabled ? 1 : 0);
    }
}

void HydroControl::setDilutionRelays(int drainRelay, int fillRelay) {
    const uint8_t previousDrain = dilutionSideMask(true);
    const uint8_t previousFill = dilutionSideMask(false);
    if (drainRelay >= 0 && drainRelay < 8) {
        dilutionDrainRelay = drainRelay;
        PreferencesManager::saveConfigInt("dil_drainRelay", drainRelay);
    }
    if (fillRelay >= 0 && fillRelay < 8) {
        dilutionFillRelay = fillRelay;
        PreferencesManager::saveConfigInt("dil_fillRelay", fillRelay);
    }
    noteDilutionSetup(previousDrain, previousFill);
}

void HydroControl::setDilutionSlaveRelays(const String& drainMac, int drainRelay,
                                          const String& fillMac, int fillRelay) {
    setDilutionRelays(drainRelay, fillRelay);
    dilutionDrainSlaveMac = drainMac;
    dilutionFillSlaveMac = fillMac;
    if (drainMac.length() > 0) {
        PreferencesManager::saveConfig("dil_drainMac", drainMac);
    }
    if (fillMac.length() > 0) {
        PreferencesManager::saveConfig("dil_fillMac", fillMac);
    }
    Serial.printf("[DILUTION] slave drain %s r%d | fill %s r%d\n",
                  drainMac.c_str(), drainRelay, fillMac.c_str(), fillRelay);
}

void HydroControl::setDilutionMates(const int drainMates[3], const int fillMates[3]) {
    const uint8_t previousDrain = dilutionSideMask(true);
    const uint8_t previousFill = dilutionSideMask(false);
    for (int i = 0; i < 3; ++i) {
        const int d = drainMates ? drainMates[i] : -1;
        const int f = fillMates ? fillMates[i] : -1;
        dilutionDrainExtra[i] = (d >= 0 && d <= 7 && d != dilutionDrainRelay) ? d : -1;
        dilutionFillExtra[i] = (f >= 0 && f <= 7 && f != dilutionFillRelay) ? f : -1;
    }
    char buf[16];
    formatDilutionMateCsv(dilutionDrainExtra, buf, sizeof(buf));
    PreferencesManager::saveConfig("dil_drainX", String(buf));
    formatDilutionMateCsv(dilutionFillExtra, buf, sizeof(buf));
    PreferencesManager::saveConfig("dil_fillX", String(buf));
    noteDilutionSetup(previousDrain, previousFill);
}

bool HydroControl::dilutionRadioBlocked() const {
    if (EspNowChannelPolicy::isProvisioningStaSuspendActive()) {
        return true;
    }
    return EspNowChannelPolicy::isProvisioningWindowActive() &&
           !ESPNowController::hasWifiCredentialsAckLatched();
}

uint8_t HydroControl::dilutionSideMask(bool drainSide) const {
    uint8_t mask = 0;
    const int primary = drainSide ? dilutionDrainRelay : dilutionFillRelay;
    const int* extras = drainSide ? dilutionDrainExtra : dilutionFillExtra;
    if (primary >= 0 && primary <= 7) {
        mask = (uint8_t)(1u << primary);
    }
    for (int i = 0; i < 3; ++i) {
        if (extras[i] >= 0 && extras[i] <= 7) {
            mask = (uint8_t)(mask | (uint8_t)(1u << extras[i]));
        }
    }
    return mask;
}

void HydroControl::rememberDilutionClaim() {
    const uint8_t claim = (uint8_t)(dilutionSideMask(true) | dilutionSideMask(false) |
                                    dilutionReleaseDrain | dilutionReleaseFill);
    static uint8_t lastSaved = 0xFF;
    if (claim == lastSaved) {
        return;
    }
    lastSaved = claim;
    PreferencesManager::saveConfigInt("dil_claim", claim);
}

static void appendMateList(const int* extras, char* buf, size_t n) {
    buf[0] = '\0';
    bool any = false;
    for (int i = 0; i < 3; ++i) {
        if (extras[i] < 0 || extras[i] > 7) {
            continue;
        }
        char piece[8];
        snprintf(piece, sizeof(piece), any ? ",%d" : "%d", extras[i]);
        if (strlen(buf) + strlen(piece) + 1 >= n) {
            break;
        }
        strcat(buf, piece);
        any = true;
    }
    if (!any && n > 1) {
        buf[0] = '-';
        buf[1] = '\0';
    }
}

void HydroControl::noteDilutionSetup(uint8_t previousDrain, uint8_t previousFill) {
    const uint8_t drainNow = dilutionSideMask(true);
    const uint8_t fillNow = dilutionSideMask(false);
    const uint8_t keep = (uint8_t)(drainNow | fillNow);
    dilutionReleaseDrain = (uint8_t)(dilutionReleaseDrain | (uint8_t)(previousDrain & (uint8_t)~keep));
    dilutionReleaseFill = (uint8_t)(dilutionReleaseFill | (uint8_t)(previousFill & (uint8_t)~keep));
    const uint8_t retired = (uint8_t)((previousDrain | previousFill) & (uint8_t)~keep);
    if (retired != 0) {
        const String& mac = dilutionDrainSlaveMac.length() > 0 ? dilutionDrainSlaveMac : dilutionFillSlaveMac;
        for (int relay = 0; relay < 8; ++relay) {
            if (retired & (uint8_t)(1u << relay)) {
                Serial.printf("[DILUTION] suelto R%d mac=%s (salió del setup)\n",
                              relay, mac.c_str());
            }
        }
    }
    rememberDilutionClaim();

    char drainList[16];
    char fillList[16];
    appendMateList(dilutionDrainExtra, drainList, sizeof(drainList));
    appendMateList(dilutionFillExtra, fillList, sizeof(fillList));
    Serial.printf("[DILUTION] setup dreno R%d extras=%s | llenado R%d extras=%s\n",
                  dilutionDrainRelay, drainList, dilutionFillRelay, fillList);

    const bool changed = previousDrain != drainNow || previousFill != fillNow;
    if (changed) {
        dilutionStraySweepPending = true;
    }
    serviceDilutionRelayRelease(true);
    if (changed && dilutionState != DILUTION_IDLE) {
        reassertDilutionPhaseOutputs(previousDrain, previousFill);
    }
}

uint32_t HydroControl::commandDilutionSlave(const String& mac, int relay, bool on) {
    if (relay < 0 || relay > 7 || mac.length() == 0 || !dilutionSlaveRelayCallback) {
        return 0;
    }
    uint8_t macBytes[6];
    if (!parseDilutionMac(mac, macBytes)) {
        return 0;
    }
    return dilutionSlaveRelayCallback(macBytes, relay, on, dilutionSlaveRelayCallbackUserData);
}

void HydroControl::cancelUnsentDilution(const String& mac, int relay) {
    if (!dilutionCancelUnsent || relay < 0 || relay > 7 || mac.length() == 0) {
        return;
    }
    uint8_t macBytes[6];
    if (!parseDilutionMac(mac, macBytes)) {
        return;
    }
    dilutionCancelUnsent(macBytes, relay, dilutionCancelUnsentUserData);
}

void HydroControl::reassertDilutionPhaseOutputs(uint8_t previousDrain, uint8_t previousFill) {
    if (dilutionRadioBlocked()) {
        return;
    }
    const bool drainPhase = dilutionState == DILUTION_WAIT_DRAIN_ACK || dilutionState == DILUTION_DRAINING;
    const bool fillPhase = dilutionState == DILUTION_WAIT_FILL_ACK || dilutionState == DILUTION_FILLING;
    const uint8_t drainNow = dilutionSideMask(true);
    const uint8_t fillNow = dilutionSideMask(false);
    if (drainPhase && drainNow == previousDrain) {
        return;
    }
    if (fillPhase && fillNow == previousFill) {
        return;
    }
    if (!drainPhase && !fillPhase) {
        return;
    }
    Serial.println("[DILUTION] la fase adopta el setup nuevo");
    if (drainPhase) {
        const uint32_t id = setDilutionRelay(dilutionDrainRelay, true);
        pulseDilutionSide(true, true);
        if (dilutionState == DILUTION_WAIT_DRAIN_ACK && id != 0) {
            beginDilutionValveWait(id, dilutionDrainRelay, true);
        }
        return;
    }
    setDilutionRelay(dilutionDrainRelay, false);
    pulseDilutionSide(true, false);
    const uint32_t id = setDilutionRelay(dilutionFillRelay, true);
    pulseDilutionSide(false, true);
    if (dilutionState == DILUTION_WAIT_FILL_ACK && id != 0) {
        beginDilutionValveWait(id, dilutionFillRelay, true);
    }
}

void HydroControl::serviceDilutionRelayRelease(bool force) {
    const bool pending = dilutionReleaseDrain != 0 || dilutionReleaseFill != 0 || dilutionStraySweepPending;
    if (!pending) {
        return;
    }
    if (dilutionRadioBlocked() || !dilutionSlaveRelayCallback) {
        return;
    }
    const unsigned long now = millis();
    if (!force && dilutionReleaseAttemptMs != 0 && (now - dilutionReleaseAttemptMs) < 2000UL) {
        return;
    }
    dilutionReleaseAttemptMs = now;

    const uint8_t keep = (uint8_t)(dilutionSideMask(true) | dilutionSideMask(false));
    const bool sameMac = dilutionDrainSlaveMac.equalsIgnoreCase(dilutionFillSlaveMac);
    bool strayFailed = false;

    auto absorb = [&](const String& mac, uint8_t& releaseBits) {
        if (!dilutionStraySweepPending || mac.length() == 0 || !dilutionOnMaskQuery) {
            if (dilutionStraySweepPending && mac.length() > 0 && !dilutionOnMaskQuery) {
                strayFailed = true;
            }
            return;
        }
        uint8_t seen = 0;
        uint8_t macBytes[6];
        if (!parseDilutionMac(mac, macBytes) ||
            !dilutionOnMaskQuery(macBytes, &seen, dilutionOnMaskQueryUserData)) {
            strayFailed = true;
            return;
        }
        const uint8_t extra = (uint8_t)(seen & (uint8_t)~keep & (uint8_t)~releaseBits);
        if (extra != 0) {
            for (int relay = 0; relay < 8; ++relay) {
                if (extra & (uint8_t)(1u << relay)) {
                    Serial.printf("[DILUTION] suelto R%d mac=%s (encendido fuera del setup)\n",
                                  relay, mac.c_str());
                }
            }
        }
        releaseBits = (uint8_t)(releaseBits | (uint8_t)(seen & (uint8_t)~keep));
    };

    if (dilutionDrainSlaveMac.length() > 0) {
        absorb(dilutionDrainSlaveMac, dilutionReleaseDrain);
    }
    if (dilutionFillSlaveMac.length() > 0 && !sameMac) {
        absorb(dilutionFillSlaveMac, dilutionReleaseFill);
    } else if (dilutionDrainSlaveMac.length() == 0) {
        absorb(dilutionFillSlaveMac, dilutionReleaseFill);
    }
    if (dilutionStraySweepPending && !strayFailed) {
        dilutionStraySweepPending = false;
    }

    auto flush = [&](const String& mac, uint8_t& bits) {
        if (mac.length() == 0 || bits == 0) {
            return;
        }
        uint8_t seen = 0;
        bool havePhoto = false;
        uint8_t macBytes[6];
        if (dilutionOnMaskQuery && parseDilutionMac(mac, macBytes)) {
            havePhoto = dilutionOnMaskQuery(macBytes, &seen, dilutionOnMaskQueryUserData);
        }
        for (int relay = 0; relay < 8; ++relay) {
            const uint8_t bit = (uint8_t)(1u << relay);
            if ((bits & bit) == 0) {
                continue;
            }
            if ((keep & bit) != 0 || (havePhoto && (seen & bit) == 0)) {
                bits = (uint8_t)(bits & (uint8_t)~bit);
                continue;
            }
            commandDilutionSlave(mac, relay, false);
        }
    };

    if (sameMac) {
        dilutionReleaseDrain = (uint8_t)(dilutionReleaseDrain | dilutionReleaseFill);
        dilutionReleaseFill = 0;
        const String& mac = dilutionDrainSlaveMac.length() > 0 ? dilutionDrainSlaveMac : dilutionFillSlaveMac;
        flush(mac, dilutionReleaseDrain);
        rememberDilutionClaim();
        return;
    }
    flush(dilutionDrainSlaveMac, dilutionReleaseDrain);
    flush(dilutionFillSlaveMac, dilutionReleaseFill);
    rememberDilutionClaim();
}

void HydroControl::pulseDilutionSide(bool drainSide, bool on) {
    const int* extras = drainSide ? dilutionDrainExtra : dilutionFillExtra;
    const int primary = drainSide ? dilutionDrainRelay : dilutionFillRelay;
    for (int i = 0; i < 3; ++i) {
        if (extras[i] < 0 || extras[i] > 7 || extras[i] == primary) {
            continue;
        }
        setDilutionRelay(extras[i], on);
    }
}

void HydroControl::setDilutionSlaveRelayCallback(DilutionSlaveRelayCallback cb, void* userData) {
    dilutionSlaveRelayCallback = cb;
    dilutionSlaveRelayCallbackUserData = userData;
}

void HydroControl::setDilutionLinkQuery(DilutionLinkQuery cb, void* userData) {
    dilutionLinkQuery = cb;
    dilutionLinkQueryUserData = userData;
}

void HydroControl::setDilutionOnMaskQuery(DilutionOnMaskQuery cb, void* userData) {
    dilutionOnMaskQuery = cb;
    dilutionOnMaskQueryUserData = userData;
}

void HydroControl::setDilutionCancelUnsent(DilutionCancelUnsentFn cb, void* userData) {
    dilutionCancelUnsent = cb;
    dilutionCancelUnsentUserData = userData;
}

void HydroControl::resetFlowSession() {
    if (waterFlowSensor) {
        waterFlowSensor->reset();
    }
}

float HydroControl::getFlowSessionLiters() {
    if (!waterFlowSensor) {
        return 0.0f;
    }
    waterFlowSensor->tick();
    return waterFlowSensor->sessionLiters();
}

void HydroControl::setProcedureRecircActive(bool active) {
    notifyPhysicalRecirc(active, "script");
}

void HydroControl::setDilutionMaxVolumeL(float maxL) {
    if (maxL > 0.0f) {
        dilutionMaxVolumeL = maxL;
        PreferencesManager::saveConfigFloat("dil_maxVol", maxL);
    }
}

void HydroControl::setDilutionFillFlowLps(float lps) {
    if (lps > 0.0f) {
        dilutionFillFlowLps = lps;
        PreferencesManager::saveConfigFloat("dil_fillLps", lps);
    }
}

void HydroControl::setFlowmeterPulsesPerLiter(float ppl) {
    if (ppl > 0.0f) {
        applyFlowCalibrationFromPpl(ppl);
        PreferencesManager::saveConfigFloat("dil_ppl", ppl);
    }
}

void HydroControl::applyFlowCalibrationFromPpl(float ppl) {
    // Solo volumen real (balde): K = FLOW_PULSES_PER_LITER / ppl.
    // No recalibrar desde EC_esperado vs EC_obtenido (física distinta: mezcla/sonda/recirc).
    if (ppl <= 0.0f || !waterFlowSensor) {
        return;
    }
    waterFlowSensor->setCalibrationFactor(FLOW_PULSES_PER_LITER / ppl);
}

bool HydroControl::isTankHighCapacitive() const {
#if HIDRO_SIMULATE_WATER_LEVELS
    return false;
#else
    // V2: nivel alto = L4 (topo / P0) — ver LEVEL_LOGIC_VERSIONS.md
    return levelBank.isAvailable() && levelBank.isWet(4);
#endif
}

void HydroControl::setEcDilutionCallback(EcDilutionCallback cb, void* userData) {
    ecDilutionCallback = cb;
    ecDilutionCallbackUserData = userData;
}

bool HydroControl::dilutionMacMatches(const uint8_t* mac, const String& configured) const {
    if (!mac || configured.length() < 11) {
        return false;
    }
    char buf[18];
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    String cfg = configured;
    cfg.toUpperCase();
    cfg.replace("-", ":");
    return cfg.equals(buf);
}

bool HydroControl::holdsDilutionValve(bool isLocal, const uint8_t* mac, int relay) const {
    if (!isDilutionActive()) {
        return false;
    }
    if (isLocal) {
        if (!dilutionUsesSlaveDrain() && relay == dilutionDrainRelay) {
            return true;
        }
        if (!dilutionUsesSlaveFill() && relay == dilutionFillRelay) {
            return true;
        }
        return false;
    }
    if (!mac) {
        return false;
    }
    if (dilutionMacMatches(mac, dilutionDrainSlaveMac)) {
        if (relay == dilutionDrainRelay) {
            return true;
        }
        for (int i = 0; i < 3; ++i) {
            if (dilutionDrainExtra[i] == relay) {
                return true;
            }
        }
    }
    if (dilutionMacMatches(mac, dilutionFillSlaveMac)) {
        if (relay == dilutionFillRelay) {
            return true;
        }
        for (int i = 0; i < 3; ++i) {
            if (dilutionFillExtra[i] == relay) {
                return true;
            }
        }
    }
    return false;
}

void HydroControl::beginDilutionValveWait(uint32_t commandId, int relay, bool expectOn) {
    dilutionPendingCommandId = commandId;
    dilutionPendingRelay = relay;
    dilutionPendingExpectOn = expectOn;
    dilutionAckResult = 0;
    dilutionAckDeadlineMs = millis() + DILUTION_VALVE_ACK_TIMEOUT_MS;
}

void HydroControl::clearDilutionValveWait() {
    dilutionPendingCommandId = 0;
    dilutionPendingRelay = -1;
    dilutionAckResult = 0;
    dilutionAckDeadlineMs = 0;
}

void HydroControl::noteDilutionAck(int relay, bool on) {
    dilutionLastAckRelay = relay;
    dilutionLastAckOn = on;
    dilutionLastAckMs = millis();
}

static bool parseDilutionMac(const String& mac, uint8_t out[6]) {
    unsigned int b0, b1, b2, b3, b4, b5;
    if (sscanf(mac.c_str(), "%x:%x:%x:%x:%x:%x", &b0, &b1, &b2, &b3, &b4, &b5) != 6) {
        return false;
    }
    out[0] = (uint8_t)b0;
    out[1] = (uint8_t)b1;
    out[2] = (uint8_t)b2;
    out[3] = (uint8_t)b3;
    out[4] = (uint8_t)b4;
    out[5] = (uint8_t)b5;
    return true;
}

void HydroControl::logDilutionLink(unsigned long now) {
    if (dilutionLinkLogMs != 0 && (now - dilutionLinkLogMs) < 5000UL) {
        return;
    }
    dilutionLinkLogMs = now;

    const bool fillPhase = dilutionState == DILUTION_WAIT_FILL_ACK || dilutionState == DILUTION_FILLING;
    const String& mac = fillPhase ? dilutionFillSlaveMac : dilutionDrainSlaveMac;
    const int relay = fillPhase ? dilutionFillRelay : dilutionDrainRelay;
    bool online = false;
    unsigned long sinceSec = 0;
    uint8_t macBytes[6];
    const bool haveMac = parseDilutionMac(mac, macBytes);
    if (haveMac && dilutionLinkQuery) {
        dilutionLinkQuery(macBytes, &online, &sinceSec, dilutionLinkQueryUserData);
    }
    const char* ackTxt = "espera";
    if (dilutionLastAckRelay == relay && dilutionLastAckMs != 0) {
        ackTxt = dilutionLastAckOn ? "ON" : "OFF";
    }
    Serial.printf("[DIL LINK] fase=%s mac=%s online=%d visto=%lus ack=R%d %s\n",
                  getDilutionPhaseName(),
                  mac.length() ? mac.c_str() : "-",
                  online ? 1 : 0,
                  sinceSec,
                  relay,
                  ackTxt);
}

bool HydroControl::dilutionLinkMute(unsigned long now) {
    if (dilutionRadioBlocked()) {
        dilutionLinkLostSinceMs = 0;
        return false;
    }
    const bool fillPhase = dilutionState == DILUTION_WAIT_FILL_ACK || dilutionState == DILUTION_FILLING;
    const String& mac = fillPhase ? dilutionFillSlaveMac : dilutionDrainSlaveMac;
    if (!dilutionUsesSlaveDrain() && !dilutionUsesSlaveFill()) {
        dilutionLinkLostSinceMs = 0;
        return false;
    }
    bool online = false;
    unsigned long sinceSec = 0;
    uint8_t macBytes[6];
    bool known = false;
    if (parseDilutionMac(mac, macBytes) && dilutionLinkQuery) {
        known = dilutionLinkQuery(macBytes, &online, &sinceSec, dilutionLinkQueryUserData);
    }
    if (known && online) {
        dilutionLinkLostSinceMs = 0;
        return false;
    }
    if (dilutionLinkLostSinceMs == 0) {
        dilutionLinkLostSinceMs = now;
        return false;
    }
    return (now - dilutionLinkLostSinceMs) >= DILUTION_LINK_LOST_ABORT_MS;
}

void HydroControl::notifyDilutionRelayAck(uint32_t commandId, bool success, bool actualOn, int relayNumber) {
    const uint32_t pending = dilutionPendingCommandId;
    if (pending == 0 || !isDilutionAwaitingValve()) {
        return;
    }
    const bool idMatch = commandId == pending;
    const bool valveMatch = relayNumber >= 0 && relayNumber == dilutionPendingRelay;
    if (!idMatch && !valveMatch) {
        return;
    }
    if (success && actualOn == dilutionPendingExpectOn) {
        dilutionAckResult = 1;
        noteDilutionAck(relayNumber, actualOn);
        Serial.printf("[DIL ACK] R%d esp=%u entra en dilución\n",
                      relayNumber, static_cast<unsigned>(commandId));
        return;
    }
    if (idMatch) {
        dilutionAckResult = -1;
    }
}

void HydroControl::notifyDilutionObservedRelay(const uint8_t* mac, int relay, bool state, bool online) {
    if (dilutionPendingCommandId == 0 || !online) {
        return;
    }
    if (relay != dilutionPendingRelay) {
        return;
    }
    if (!holdsDilutionValve(false, mac, relay)) {
        return;
    }
    if (state == dilutionPendingExpectOn) {
        dilutionAckResult = 1;
        noteDilutionAck(relay, state);
    }
}

void HydroControl::confirmDilutionValveAck() {
    clearDilutionValveWait();
    const unsigned long now = millis();
    if (dilutionState == DILUTION_WAIT_DRAIN_ACK) {
        dilutionState = DILUTION_DRAINING;
        dilutionStateStartMs = now;
        dilutionDrainStartMs = now;
        Serial.println("✅ [DILUTION] ACK dreno ON — contando litros");
        Serial.printf("💧 [DILUTION] dreno 0.00 / %.2f L\n", dilutionTargetL);
        showMessage("Drenando...");
    } else if (dilutionState == DILUTION_WAIT_FILL_ACK) {
        dilutionState = DILUTION_FILLING;
        dilutionStateStartMs = now;
        dilutionFillStartMs = now;
        Serial.println("✅ [DILUTION] ACK fill ON — repondo até L4");
        showMessage("Repondo agua");
    }
    notifyEcOperationChanged();
}

bool HydroControl::processDilutionValveWait(unsigned long now) {
    if (!isDilutionAwaitingValve()) {
        return false;
    }

    const int8_t ack = dilutionAckResult;
    if (ack == 1) {
        confirmDilutionValveAck();
        return false;
    }

    if (dilutionRadioBlocked()) {
        dilutionAckDeadlineMs = now + 1000UL;
        return true;
    }

    const bool timedOut = (int32_t)(now - dilutionAckDeadlineMs) >= 0;
    if (ack != -1 && !timedOut) {
        return true;
    }

    if (dilutionLinkMute(now)) {
        Serial.println("❌ [DILUTION] esclavo mudo — válvulas OFF, abortado");
        finishDilutionSequence(false);
        return true;
    }

    if (dilutionState == DILUTION_WAIT_DRAIN_ACK) {
        Serial.println("⚠️ [DILUTION] dreno sin ACK — reintento ON");
        const uint32_t retryId = setDilutionRelay(dilutionDrainRelay, true);
        pulseDilutionSide(true, true);
        if (retryId == 0) {
            beginDilutionValveWait(1, dilutionDrainRelay, true);
        } else {
            beginDilutionValveWait(retryId, dilutionDrainRelay, true);
        }
        return true;
    }

    Serial.println("⚠️ [DILUTION] fill sin ACK — reintento ON");
    const uint32_t retryId = setDilutionRelay(dilutionFillRelay, true);
    pulseDilutionSide(false, true);
    if (retryId == 0) {
        beginDilutionValveWait(1, dilutionFillRelay, true);
    } else {
        beginDilutionValveWait(retryId, dilutionFillRelay, true);
    }
    return true;
}

uint32_t HydroControl::setDilutionRelay(int relayIndex, bool on) {
    auto invokeSlave = [&](const String& mac) -> uint32_t {
        if (mac.length() == 0 || !dilutionSlaveRelayCallback) {
            return 0;
        }
        unsigned int b0, b1, b2, b3, b4, b5;
        if (sscanf(mac.c_str(), "%x:%x:%x:%x:%x:%x", &b0, &b1, &b2, &b3, &b4, &b5) != 6) {
            return 0;
        }
        uint8_t macBytes[6] = {
            (uint8_t)b0, (uint8_t)b1, (uint8_t)b2, (uint8_t)b3, (uint8_t)b4, (uint8_t)b5
        };
        return dilutionSlaveRelayCallback(macBytes, relayIndex, on, dilutionSlaveRelayCallbackUserData);
    };

    auto isMate = [](const int* extras, int relay) {
        for (int i = 0; i < 3; ++i) {
            if (extras[i] == relay) {
                return true;
            }
        }
        return false;
    };
    if ((relayIndex == dilutionDrainRelay || isMate(dilutionDrainExtra, relayIndex)) &&
        dilutionDrainSlaveMac.length() > 0) {
        return invokeSlave(dilutionDrainSlaveMac);
    }
    if ((relayIndex == dilutionFillRelay || isMate(dilutionFillExtra, relayIndex)) &&
        dilutionFillSlaveMac.length() > 0) {
        return invokeSlave(dilutionFillSlaveMac);
    }

    if (relayIndex < 0 || relayIndex >= 8) {
        return 0;
    }
    return writeLocalPumpPin(relayIndex, on) ? 1u : 0u;
}

static String makeDilutionSequenceId() {
    return String("dil") + String(millis());
}

bool HydroControl::startEcDilution(float volumeLiters, const char* source) {
    if (volumeLiters < 0.1f) {
        Serial.println("[DILUTION] volume < 0.1 L — ignorado");
        return false;
    }
    if (volumeLiters > dilutionMaxVolumeL) {
        Serial.printf("[DILUTION] volume %.2f L > max %.2f L\n", volumeLiters, dilutionMaxVolumeL);
        return false;
    }
    if (dilutionDrainRelay < 0 || dilutionFillRelay < 0) {
        Serial.println("[DILUTION] relés dreno/llenado no configurados");
        return false;
    }
    if (dilutionDrainSlaveMac.length() == 0 || dilutionFillSlaveMac.length() == 0) {
        Serial.println("[DILUTION] MAC slave dreno/reposição não configurado");
        return false;
    }
    if (currentState != IDLE || dilutionState != DILUTION_IDLE) {
        Serial.println("[DILUTION] sistema ocupado");
        return false;
    }
    if (!tankLevelOk) {
        Serial.println("[DILUTION] nivel bajo — abortado");
        return false;
    }
    if (!ecValid) {
        Serial.println("[DILUTION] EC inválida");
        return false;
    }
#if USE_PH_MODBUS_SENSOR && HIDRO_EC_REQUIRES_PH_MODBUS
    if (!phValid) {
        Serial.println("[DILUTION] pH Modbus inválido — abortado");
        return false;
    }
#endif
    if (dilutionRadioBlocked()) {
        static unsigned long lastRadioLog = 0;
        const unsigned long nowMs = millis();
        if (nowMs - lastRadioLog >= 5000UL) {
            lastRadioLog = nowMs;
            Serial.println("[DILUTION] radio en provisioning — el ciclo no arranca");
        }
        return false;
    }

    serviceDilutionRelayRelease(true);

    dilutionTargetL = volumeLiters;
    dilutionProgressL = 0.0f;
    dilutionDrainMeasuredL = 0.0f;
    dilutionProgressPublishedL = 0.0f;
    dilutionEcBefore = ec;
    dilutionSource = source ? source : "manual";
    dilutionSequenceId = makeDilutionSequenceId();
    dilutionStateStartMs = millis();
    dilutionDrainStartMs = dilutionStateStartMs;
    dilutionLastPulseMs = dilutionDrainStartMs;
    if (waterFlowSensor) {
        waterFlowSensor->enable();
        waterFlowSensor->reset();
    }
    dilutionLastPulseCount = waterFlowSensor ? waterFlowSensor->lastWindowPulses() : 0;
    dilutionLinkLostSinceMs = 0;
    dilutionLinkLogMs = 0;
    dilutionLastAckRelay = -1;
    dilutionLastAckOn = false;
    dilutionLastAckMs = 0;

    if (dilutionUsesSlaveDrain()) {
        dilutionState = DILUTION_WAIT_DRAIN_ACK;
        beginDilutionValveWait(0xFFFFFFFFu, dilutionDrainRelay, true);
    }

    setDilutionRelay(dilutionFillRelay, false);
    pulseDilutionSide(false, false);
    const uint32_t drainCmd = setDilutionRelay(dilutionDrainRelay, true);
    if (drainCmd == 0) {
        Serial.println("[DILUTION] dreno no aceptado — intento anulado, sin cola");
        cancelUnsentDilution(dilutionDrainSlaveMac, dilutionDrainRelay);
        for (int i = 0; i < 3; ++i) {
            cancelUnsentDilution(dilutionDrainSlaveMac, dilutionDrainExtra[i]);
        }
        clearDilutionValveWait();
        dilutionState = DILUTION_IDLE;
        if (waterFlowSensor) {
            waterFlowSensor->disable();
        }
        dilutionTargetL = 0.0f;
        dilutionSequenceId = "";
        return false;
    }
    pulseDilutionSide(true, true);

    if (dilutionUsesSlaveDrain()) {
        if (dilutionAckResult != 1) {
            dilutionPendingCommandId = drainCmd;
        }
        Serial.println("⏳ [DILUTION] esperando ACK dreno ON");
        showMessage("Ack dreno");
    } else {
        dilutionState = DILUTION_DRAINING;
        showMessage("Drenando...");
    }

    Serial.println("\n💧 === DILUIÇÃO EC (modo A) ===");
    Serial.printf("📊 EC: %.0f µS/cm | SP: %.0f\n", ec, ecSetpoint);
    Serial.printf("🎯 Volume dreno+reposição: %.2f L | fonte: %s\n", volumeLiters, dilutionSource);
    Serial.println("================================\n");

    notifyEcOperationChanged();
    return true;
}

void HydroControl::finishDilutionDrainPhase() {
    setDilutionRelay(dilutionDrainRelay, false);
    pulseDilutionSide(true, false);
    dilutionDrainMeasuredL = waterFlowSensor ? waterFlowSensor->totalLiters() : dilutionProgressL;
    if (dilutionDrainMeasuredL < 0.05f) {
        dilutionDrainMeasuredL = dilutionTargetL;
    }
    dilutionProgressL = 0.0f;
    dilutionProgressPublishedL = 0.0f;
    dilutionStateStartMs = millis();
    dilutionFillStartMs = dilutionStateStartMs;
    if (waterFlowSensor) {
        waterFlowSensor->reset();
    }
    if (dilutionFillFlowLps > 0.0f) {
        dilutionFillDurationMs = (unsigned long)((dilutionDrainMeasuredL / dilutionFillFlowLps) * 2000.0f);
        if (dilutionFillDurationMs < 1000UL) {
            dilutionFillDurationMs = 1000UL;
        }
    } else {
        dilutionFillDurationMs = 60000UL;
    }

    if (dilutionUsesSlaveFill()) {
        dilutionState = DILUTION_WAIT_FILL_ACK;
        beginDilutionValveWait(0xFFFFFFFFu, dilutionFillRelay, true);
    }

    const uint32_t fillCmd = setDilutionRelay(dilutionFillRelay, true);
    pulseDilutionSide(false, true);
    Serial.printf("💧 [DILUTION] Dreno OK %.2f L — repondo até nível alto\n",
                  dilutionDrainMeasuredL);

    if (dilutionUsesSlaveFill()) {
        if (fillCmd == 0 && dilutionAckResult != 1) {
            Serial.println("❌ [DILUTION] fill ON rechazado — reintento en loop");
            dilutionPendingCommandId = 1;
        } else if (dilutionAckResult != 1) {
            dilutionPendingCommandId = fillCmd;
        }
        Serial.println("⏳ [DILUTION] esperando ACK fill ON");
        showMessage("Ack fill");
    } else {
        dilutionState = DILUTION_FILLING;
        showMessage("Repondo agua");
    }
    notifyEcOperationChanged();
}

void HydroControl::emitEcDilutionEvent() {
    if (!ecDilutionCallback) {
        return;
    }
    EcDilutionEvent event = {};
    dilutionSequenceId.toCharArray(event.sequenceId, sizeof(event.sequenceId));
    event.ecBefore = dilutionEcBefore;
    event.ecSetpoint = ecSetpoint;
    event.volumeTargetL = dilutionTargetL;
    event.volumeMeasuredL = dilutionDrainMeasuredL;
    const unsigned long drainMs = dilutionFillStartMs > dilutionDrainStartMs
        ? (dilutionFillStartMs - dilutionDrainStartMs) : 0;
    const unsigned long fillMs = dilutionStateStartMs > dilutionFillStartMs
        ? (millis() - dilutionFillStartMs) : 0;
    event.drainDurationSec = drainMs / 1000.0f;
    event.fillDurationSec = fillMs / 1000.0f;
    event.source = dilutionSource ? dilutionSource : "manual";
    ecDilutionCallback(&event, ecDilutionCallbackUserData);
}

void HydroControl::finishDilutionSequence(bool success) {
    clearDilutionValveWait();
    setDilutionRelay(dilutionDrainRelay, false);
    pulseDilutionSide(true, false);
    setDilutionRelay(dilutionFillRelay, false);
    pulseDilutionSide(false, false);
    if (success) {
        emitEcDilutionEvent();
        // Recirculação pós-reposição: sempre (mínimo 1 s se config=0).
        const unsigned long recircSec =
            tempoRecirculacaoSeconds > 0 ? tempoRecirculacaoSeconds : 60UL;
        dilutionState = DILUTION_RECIRCULATING;
        dilutionStateStartMs = millis();
        notifyPhysicalRecirc(true, "ec");
        Serial.printf("⏳ [DILUTION] Recirc %lu s pós-diluição (obrigatório)\n", recircSec);
        showMessage("Recirc dil");
        // Guardar segundos efectivos en el countdown (si era 0, usar 60).
        if (tempoRecirculacaoSeconds == 0) {
            tempoRecirculacaoSeconds = recircSec;
        }
    } else {
        dilutionState = DILUTION_IDLE;
        dilutionTargetL = 0.0f;
        dilutionProgressL = 0.0f;
        dilutionSequenceId = "";
        if (waterFlowSensor) {
            waterFlowSensor->disable();
        }
        showMessage("Dil cancel");
        Serial.println("🛑 [DILUTION] Sequência abortada");
    }
    notifyEcOperationChanged();
}

void HydroControl::processDilution() {
    serviceDilutionRelayRelease(false);
    if (dilutionState == DILUTION_IDLE) {
        return;
    }

    const unsigned long now = millis();
    const float publishDeltaL = 0.1f;
    logDilutionLink(now);

    if (processDilutionValveWait(now)) {
        return;
    }

    if (dilutionState == DILUTION_DRAINING) {
        if (waterFlowSensor) {
            waterFlowSensor->tick();
            dilutionProgressL = waterFlowSensor->totalLiters();
        }
        if (fabsf(dilutionProgressL - dilutionProgressPublishedL) >= publishDeltaL) {
            dilutionProgressPublishedL = dilutionProgressL;
            Serial.printf("💧 [DILUTION] dreno %.2f / %.2f L\n", dilutionProgressL, dilutionTargetL);
            notifyEcOperationChanged();
        }
        if (dilutionLinkMute(now)) {
            Serial.println("❌ [DILUTION] esclavo mudo en dreno — válvulas OFF, abortado");
            finishDilutionSequence(false);
            return;
        }
        if (dilutionProgressL >= (dilutionTargetL - 0.05f)) {
            finishDilutionDrainPhase();
        }
        return;
    }

    if (dilutionState == DILUTION_FILLING) {
        if (dilutionLinkMute(now)) {
            Serial.println("❌ [DILUTION] esclavo mudo en llenado — válvulas OFF, abortado");
            finishDilutionSequence(false);
            return;
        }
        // Reposição: fin solo por nivel alto (L4). Sin timeout de aborto.
        bool tankHigh = isTankHighCapacitive();
#if HIDRO_SIMULATE_WATER_LEVELS
        if (!tankHigh && (now - dilutionFillStartMs) >= DILUTION_FILL_SIM_HIGH_MS) {
            tankHigh = true;
            Serial.println(
                "✅ [DILUTION] Reposição — HIGH simulado (HIDRO_SIMULATE_WATER_LEVELS)");
        }
#endif
        if (tankHigh) {
            setDilutionRelay(dilutionFillRelay, false);
            pulseDilutionSide(false, false);
            dilutionProgressL = dilutionDrainMeasuredL;
            Serial.println("✅ [DILUTION] Reposição — nível alto alcançado");
            finishDilutionSequence(true);
        }
        return;
    }

    if (dilutionState == DILUTION_RECIRCULATING) {
        const unsigned long elapsedSec = (now - dilutionStateStartMs) / 1000UL;
        if (elapsedSec >= tempoRecirculacaoSeconds) {
            notifyPhysicalRecirc(false, "ec");
            Serial.println("✅ [DILUTION] Recirculação pós-diluição OK");
            dilutionState = DILUTION_IDLE;
            dilutionTargetL = 0.0f;
            dilutionProgressL = 0.0f;
            dilutionSequenceId = "";
            clearDilutionValveWait();
            if (waterFlowSensor) {
                waterFlowSensor->disable();
            }
            lastECCheck = now;
            lastECCheckAtMs = now;
            showMessage("Diluicao OK");
            completeAutoEcGracefulStopIfNeeded();
            notifyEcOperationChanged();
        }
    }
}

bool HydroControl::processEcSerialCommand(const String& command) {
    if (!ecSensor) {
        return false;
    }
    if (command == "EC CAL 1413") {
        Serial.println("[EC] Iniciando calibracion con solucion 1413 uS/cm...");
        const bool ok = calibrateTDSWithSolution1413();
        Serial.println(ok ? "[EC] Calibracion OK" : "[EC] Calibracion fallida");
        return true;
    }
    if (command.startsWith("EC K ")) {
        const float k = command.substring(5).toFloat();
        setTDSCalibrationFactor(k);
        Serial.printf("[EC] Factor K aplicado: %.4f\n", getTDSCalibrationFactor());
        return true;
    }
    if (command == "EC STATUS") {
        Serial.printf("[EC] GPIO=%u K=%.4f Vmax=%.2f EC=%.0f uS/cm valid=%s\n",
                        EC_SENSOR_ANALOG_PIN,
                        getTDSCalibrationFactor(),
                        getTDSVRef(),
                        ec,
                        ecValid ? "yes" : "no");
        return true;
    }
    return false;
}
