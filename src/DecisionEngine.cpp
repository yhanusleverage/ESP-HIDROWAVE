#include "DecisionEngine.h"
#include "Config.h"
#include "MasterSlaveManager.h"
#include "RelayCoordinator.h"
#include "ScriptRunner.h"
#include "TankProcedureFsm.h"
#include "ResourceTelemetry.h"

namespace {

bool levelLabelExpectsWet(const String& label) {
    if (label == "alto" || label == "mojado" || label == "cheio" || label == "on" || label == "true") {
        return true;
    }
    if (label == "vazio" || label == "seco" || label == "baixo" || label == "off" || label == "false") {
        return false;
    }
    return false;
}

bool getLevelWetFromState(const String& sensorName, const SystemState& state) {
    if (sensorName == "level_1") return state.level_1;
    if (sensorName == "level_2") return state.level_2;
    if (sensorName == "level_3") return state.level_3;
    if (sensorName == "level_4") return state.level_4;
    return false;
}

bool evaluateDiscreteLevelCondition(const RuleCondition& condition, const SystemState& state) {
    const bool actualWet = getLevelWetFromState(condition.sensor_name, state);
    const String expected = condition.string_value.length() > 0
        ? condition.string_value
        : String(condition.value_min > 0.5f ? "alto" : "vazio");
    const bool expectWet = levelLabelExpectsWet(expected);

    switch (condition.op) {
        case OP_EQUAL:
            return actualWet == expectWet;
        case OP_NOT_EQUAL:
            return actualWet != expectWet;
        default:
            return false;
    }
}

bool evaluateWaterLevelCondition(const RuleCondition& condition, const SystemState& state) {
    String actual = String(state.water_level);
    String expected = condition.string_value.length() > 0
        ? condition.string_value
        : String("medio");
    actual.toLowerCase();
    expected.toLowerCase();
    // Compat breve: medio_baixo ≡ medio (2/4)
    if (actual == "medio_baixo") actual = "medio";
    if (expected == "medio_baixo") expected = "medio";

    switch (condition.op) {
        case OP_EQUAL:
            return actual == expected;
        case OP_NOT_EQUAL:
            return actual != expected;
        default:
            return false;
    }
}

/** Solo para `rule_json` string (sobre MQTT). 4 KB truncaba Full recharge. */
size_t nestedRuleJsonCapacity(size_t rawLen) {
    size_t cap = rawLen + (rawLen / 2) + 1024;
    if (cap < 24576) {
        cap = 24576;
    }
    const uint32_t maxAlloc = ESP.getMaxAllocHeap();
    if (maxAlloc > 1024 && cap + 512 > maxAlloc) {
        size_t minCap = rawLen + (rawLen / 2) + 512;
        if (minCap < 2048) {
            minCap = 2048;
        }
        if (minCap + 512 <= maxAlloc) {
            cap = minCap;
        }
    }
    return cap;
}

bool finishRuleActuation(const String& rule_id, const char* act, int relay,
                         uint32_t heapBefore, bool ok) {
    const uint32_t heapAfter = ESP.getFreeHeap();
    const int32_t d = static_cast<int32_t>(heapAfter) - static_cast<int32_t>(heapBefore);
    ResourceTelemetry::noteRuleFire(rule_id.c_str(), d);
#if RESOURCE_SERIAL_DEBUG
    Serial.printf("[RULE-HEAP] id=%s act=%s R%d before=%u after=%u d=%ld ok=%d\n",
                  rule_id.c_str(),
                  act != nullptr ? act : "?",
                  relay,
                  static_cast<unsigned>(heapBefore),
                  static_cast<unsigned>(heapAfter),
                  static_cast<long>(d),
                  ok ? 1 : 0);
#endif
    return ok;
}

}  // namespace

// ===== CONSTRUTOR E DESTRUTOR =====
DecisionEngine::DecisionEngine() : 
    last_evaluation(0),
    evaluation_interval(DEFAULT_EVALUATION_INTERVAL),
    dry_run_mode(false),
    total_evaluations(0),
    total_actions_executed(0),
    total_safety_blocks(0),
    masterManager(nullptr),
    relayCoordinator(nullptr),
    rule_executed_mirror_callback(nullptr),
    rule_executed_mirror_user_data(nullptr),
    rule_ack_ticket_callback(nullptr),
    rule_ack_ticket_user_data(nullptr) {
}

DecisionEngine::~DecisionEngine() {
    end();
}

// ===== CONTROLE PRINCIPAL =====
bool DecisionEngine::begin() {
    Serial.println("🧠 Inicializando Decision Engine...");
    
    // Misma partición que el resto del firmware (platformio: board_build.filesystem = spiffs).
    // LittleFS.begin() sobre imagen SPIFFS → "Corrupted dir pair" y DE no arranca.
    if (!SPIFFS.begin(true)) {
        Serial.println("❌ Erro ao montar SPIFFS (reglas /rules.json)");
        return false;
    }
    
    // Carregar regras do arquivo
    if (!loadRulesFromFile()) {
        Serial.println("⚠️ Nenhuma regra carregada - iniciando com regras padrão");
        
        // Criar regras de exemplo para demonstração
        createDefaultRules();
    }
    
    Serial.printf("✅ Decision Engine iniciado com %d regras\n", rules.size());
    Serial.printf("🔄 Intervalo de avaliação: %lu ms\n", evaluation_interval);
    Serial.printf("🧪 Modo dry-run: %s\n", dry_run_mode ? "ATIVADO" : "DESATIVADO");
    
    ScriptRunnerManager::instance().setTankProcedureGateCallback(
        [this](bool active) {
            if (tank_procedure_gate_callback) {
                tank_procedure_gate_callback(active);
            }
        });
    TankProcedureFsmManager::instance().setTankProcedureGateCallback(
        [this](bool active) {
            if (tank_procedure_gate_callback) {
                tank_procedure_gate_callback(active);
            }
        });
    
    return true;
}

void DecisionEngine::loop() {
    unsigned long now = millis();
    
    // Verificar se é hora de avaliar regras
    if (now - last_evaluation >= evaluation_interval) {
        evaluateAllRules();
        last_evaluation = now;
        total_evaluations++;
    }

    ScriptRunnerManager::instance().tickAll(current_state,
        [this](int relay, bool on, const String& targetDeviceId, unsigned long durationMs,
               int priority, const String& ruleId) {
            if (dry_run_mode) {
                Serial.printf("🧪 [SCRIPT DRY-RUN] rule=%s relay=%d %s device=%s %lu ms pri=%d\n",
                    ruleId.c_str(), relay, on ? "ON" : "OFF", targetDeviceId.c_str(),
                    durationMs, priority);
                return;
            }
            if (relay < 0 || relay >= MAX_RELAYS) {
                Serial.printf("⚠️ [SCRIPT] relay=%d inválido (regra=%s) — skip\n",
                              relay, ruleId.c_str());
                return;
            }
            RuleAction action;
            action.type = on ? RELAY_ON : RELAY_OFF;
            action.target_relay = relay;
            action.target_device_id = sanitizeDeviceIdOrMac(targetDeviceId);
            action.duration_ms = durationMs;
            const RelayOwner owner = (priority >= TANK_SCRIPT_PRIORITY_THRESHOLD)
                ? RelayOwner::TankScriptP1
                : RelayOwner::DecisionRule;
            const String rid = ruleId.length() > 0 ? ruleId : String("script");
            executeRelayAction(action, rid, owner);
        });

    TankProcedureFsmManager::instance().tickAll(current_state,
        [this](int relay, bool on, const String& targetDeviceId, unsigned long durationMs,
               int priority, const String& ruleId) {
            if (dry_run_mode) {
                Serial.printf("🧪 [PROC DRY-RUN] rule=%s relay=%d %s\n",
                              ruleId.c_str(), relay, on ? "ON" : "OFF");
                return;
            }
            if (relay < 0 || relay >= MAX_RELAYS) {
                return;
            }
            RuleAction action;
            action.type = on ? RELAY_ON : RELAY_OFF;
            action.target_relay = relay;
            action.target_device_id = sanitizeDeviceIdOrMac(targetDeviceId);
            action.duration_ms = durationMs;
            const RelayOwner owner = (priority >= TANK_SCRIPT_PRIORITY_THRESHOLD)
                ? RelayOwner::TankScriptP1
                : RelayOwner::DecisionRule;
            executeRelayAction(action, ruleId.length() > 0 ? ruleId : String("proc"), owner);
        });
}

void DecisionEngine::end() {
    Serial.println("🧠 Finalizando Decision Engine...");
    rules.clear();
}

// ===== GERENCIAMENTO DE REGRAS =====
bool DecisionEngine::loadRulesFromFile(const String& filename) {
    if (!SPIFFS.exists(filename)) {
        Serial.println("⚠️ Arquivo de regras não encontrado: " + filename);
        return false;
    }
    
    File file = SPIFFS.open(filename, "r");
    if (!file) {
        Serial.println("❌ Erro ao abrir arquivo de regras");
        return false;
    }
    
    const size_t len = file.size();
    if (len == 0 || len > 48000) {
        file.close();
        Serial.printf("❌ [DE] rules.json tamaño inválido %u\n", static_cast<unsigned>(len));
        return false;
    }
    char *raw = static_cast<char *>(malloc(len + 1));
    if (!raw) {
        file.close();
        Serial.println("❌ [DE] rules.json sin buffer de lectura");
        return false;
    }
    const size_t nread = file.read(reinterpret_cast<uint8_t *>(raw), len);
    raw[nread] = '\0';
    file.close();

    // ArduinoJson 6.21 necesita más bytes que el archivo (slots + strings).
    // No recortar cap a maxAlloc: un documento corto devuelve NoMemory y el
    // purge antiguo borraba reglas vivas de SPIFFS.
    size_t cap = nread + (nread / 2) + 1024;
    if (cap < 4096) {
        cap = 4096;
    }
    const uint32_t heapNow = ESP.getFreeHeap();
    const uint32_t maxAlloc = ESP.getMaxAllocHeap();
    Serial.printf("[DE] rules.json nread=%u cap=%u heap=%u maxAlloc=%u\n",
                  static_cast<unsigned>(nread), static_cast<unsigned>(cap),
                  static_cast<unsigned>(heapNow), static_cast<unsigned>(maxAlloc));
    DynamicJsonDocument doc(cap);
    if (doc.capacity() == 0) {
        free(raw);
        Serial.printf("❌ [DE] rules.json sin documento JSON cap=%u maxAlloc=%u — SPIFFS intacto\n",
                      static_cast<unsigned>(cap), static_cast<unsigned>(maxAlloc));
        return false;
    }
    const DeserializationError error = deserializeJson(doc, raw);
    free(raw);

    if (error) {
        Serial.println("❌ Erro ao parsear JSON das regras: " + String(error.c_str()));
        Serial.println("❌ [DE] rules.json no cargado — SPIFFS intacto");
        return false;
    }
    if (doc.overflowed()) {
        Serial.printf("❌ [DE] rules.json overflow mem=%u nread=%u cap=%u — SPIFFS intacto\n",
                      static_cast<unsigned>(doc.memoryUsage()),
                      static_cast<unsigned>(nread), static_cast<unsigned>(cap));
        return false;
    }

    rules.clear();
    ScriptRunnerManager::instance().clear();
    TankProcedureFsmManager::instance().clear();

    int skipped = 0;
    JsonArray rules_array = doc["rules"].as<JsonArray>();
    for (JsonObject rule_json : rules_array) {
        DecisionRule rule;
        const char* peekId = rule_json["rule_id"] | rule_json["id"] | "?";
        if (parseRuleFromJSON(rule_json, rule)) {
            String validation_error;
            if (validateRule(rule, validation_error)) {
                rules.push_back(rule);
                Serial.println("✅ Regra carregada: " + rule.name);
            } else {
                skipped++;
                Serial.printf("⚠️ Regra SPIFFS ignorada (%s): %s\n",
                              rule.id.c_str(), validation_error.c_str());
            }
        } else {
            skipped++;
            Serial.printf(
                "⚠️ Regra SPIFFS ignorada id=%s cond=%d conds=%d script=%d actions=%d rule_json=%d heap=%u maxAlloc=%u\n",
                peekId,
                rule_json.containsKey("condition") ? 1 : 0,
                rule_json.containsKey("conditions") ? 1 : 0,
                rule_json.containsKey("script") ? 1 : 0,
                rule_json.containsKey("actions") ? 1 : 0,
                rule_json.containsKey("rule_json") ? 1 : 0,
                static_cast<unsigned>(ESP.getFreeHeap()),
                static_cast<unsigned>(ESP.getMaxAllocHeap()));
        }
    }

    Serial.printf("📋 %d regras carregadas do arquivo", rules.size());
    if (skipped > 0) {
        Serial.printf(" (%d ignoradas, SPIFFS intacto)", skipped);
    }
    Serial.println();
    return true;
}

bool DecisionEngine::saveRulesToFile(const String& filename) {
    /* Una regla por documento chico. Un bloque de 32 KB falla con el heap partido
     * (maxAlloc ~40 KB aunque haya 70 KB libres). */
    auto writeOne = [this](File &out, const DecisionRule &rule) -> bool {
        const size_t caps[] = {4096, 8192, 12288};
        for (size_t cap : caps) {
            if (ESP.getMaxAllocHeap() < cap + 512) {
                continue;
            }
            DynamicJsonDocument doc(cap);
            if (doc.capacity() == 0) {
                continue;
            }
            JsonObject obj = doc.to<JsonObject>();
            ruleToJSON(rule, obj, doc);
            if (doc.overflowed()) {
                continue;
            }
            serializeJson(doc, out);
            return true;
        }
        Serial.printf("❌ [DE] regla no cabe al guardar %s\n", rule.id.c_str());
        return false;
    };

    const String tmpName = filename + ".tmp";
    File file = SPIFFS.open(tmpName, "w");
    if (!file) {
        Serial.println("❌ Erro ao criar arquivo de regras");
        return false;
    }
    file.print("{\"rules\":[");
    bool first = true;
    bool ok = true;
    for (const auto &rule : rules) {
        if (!first) {
            file.print(',');
        }
        if (!writeOne(file, rule)) {
            ok = false;
            break;
        }
        first = false;
    }
    if (ok) {
        file.print("]}");
    }
    file.close();
    if (!ok) {
        SPIFFS.remove(tmpName);
        Serial.printf("❌ [DE] saveRulesToFile abort maxAlloc=%u\n",
                      static_cast<unsigned>(ESP.getMaxAllocHeap()));
        return false;
    }
    if (SPIFFS.exists(filename)) {
        SPIFFS.remove(filename);
    }
    if (!SPIFFS.rename(tmpName, filename)) {
        Serial.printf("❌ [DE] rename %s → %s\n", tmpName.c_str(), filename.c_str());
        return false;
    }
    Serial.printf("✅ Regras salvas em: %s (%u)\n", filename.c_str(),
                  static_cast<unsigned>(rules.size()));
    return true;
}

bool DecisionEngine::addRule(const DecisionRule& rule) {
    if (rules.size() >= MAX_RULES) {
        Serial.println("❌ Limite máximo de regras atingido");
        return false;
    }
    
    // Verificar se ID já existe
    for (const auto& existing_rule : rules) {
        if (existing_rule.id == rule.id) {
            Serial.println("❌ Regra com ID já existe: " + rule.id);
            return false;
        }
    }
    
    String validation_error;
    if (!validateRule(rule, validation_error)) {
        Serial.println("❌ Regra inválida: " + validation_error);
        return false;
    }
    
    rules.push_back(rule);
    Serial.println("✅ Regra adicionada: " + rule.name);
    return true;
}

bool DecisionEngine::removeRule(const String& rule_id) {
    for (auto it = rules.begin(); it != rules.end(); ++it) {
        if (it->id == rule_id) {
            Serial.println("🗑️ Removendo regra: " + it->name);
            ScriptRunnerManager::instance().removeByRuleId(rule_id);
            TankProcedureFsmManager::instance().removeByRuleId(rule_id);
            rules.erase(it);
            return true;
        }
    }
    Serial.println("❌ Regra não encontrada: " + rule_id);
    return false;
}

bool DecisionEngine::upsertRuleFromJson(const JsonObject& json_rule, bool persist) {
    // NÃO remover ScriptRunner antes do parse: se o JSON falhar/overflow,
    // o script anterior (ex.: só-dreno) deve continuar vivo.
    DecisionRule rule;
    if (!parseRuleFromJSON(json_rule, rule)) {
        Serial.println("❌ [DE] upsertRuleFromJson: parse falhou (script anterior preservado)");
        return false;
    }
    String validation_error;
    if (!validateRule(rule, validation_error)) {
        Serial.println("❌ [DE] upsertRuleFromJson inválida: " + validation_error);
        return false;
    }

    bool replaced = false;
    for (auto& existing : rules) {
        if (existing.id == rule.id) {
            // Retained MQTT re-upsert de fn_recirc reseteava last_execution=0 →
            // re-disparo imediato + ACK "OK recirculação" junto ao procedure_finished.
            // Preservar runtime só se já estava enabled (não muda o centro da operação).
            const bool preserveFnCircRuntime =
                existing.enabled && rule.enabled &&
                (rule.id == "fn_recirculacao_continua" || rule.id == "fn_circulation");
            const unsigned long prevLast = existing.last_execution;
            const unsigned long prevCount = existing.execution_count_hour;
            const unsigned long prevHour = existing.hour_reset_time;
            const bool prevActive = existing.currently_active;

            existing = rule;
            if (preserveFnCircRuntime) {
                existing.last_execution = prevLast;
                existing.execution_count_hour = prevCount;
                existing.hour_reset_time = prevHour;
                existing.currently_active = prevActive;
                Serial.printf(
                    "[DE] fn_recirc upsert — runtime preserved rule=%s (no re-fire)\n",
                    rule.id.c_str());
            }
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        if (rules.size() >= MAX_RULES) {
            Serial.println("❌ [DE] upsert: limite de regras");
            return false;
        }
        rules.push_back(rule);
    }

    Serial.printf("✅ [DE] Regra %s %s: %s has_script=%d\n",
                  replaced ? "atualizada" : "adicionada",
                  rule.id.c_str(), rule.name.c_str(), rule.has_script ? 1 : 0);

    // Commit runners: parse ya cargó Script o Tank FSM.
    if (!rule.enabled || !rule.has_script) {
        ScriptRunnerManager::instance().removeByRuleId(rule.id);
        TankProcedureFsmManager::instance().removeByRuleId(rule.id);
    } else if (TankProcedureFsmManager::instance().hasRule(rule.id)) {
        ScriptRunnerManager::instance().removeByRuleId(rule.id);
    }

    if (persist) {
        saveRulesToFile();
    }
    return true;
}

bool DecisionEngine::updateRule(const String& rule_id, const DecisionRule& new_rule) {
    for (auto& rule : rules) {
        if (rule.id == rule_id) {
            String validation_error;
            if (!validateRule(new_rule, validation_error)) {
                Serial.println("❌ Regra atualizada inválida: " + validation_error);
                return false;
            }
            rule = new_rule;
            Serial.println("✅ Regra atualizada: " + rule.name);
            return true;
        }
    }
    Serial.println("❌ Regra não encontrada para atualização: " + rule_id);
    return false;
}

DecisionRule* DecisionEngine::getRule(const String& rule_id) {
    for (auto& rule : rules) {
        if (rule.id == rule_id) {
            return &rule;
        }
    }
    return nullptr;
}

// ===== AVALIAÇÃO E EXECUÇÃO =====
void DecisionEngine::updateSystemState(const SystemState& state) {
    current_state = state;
    current_state.last_update = millis();
}

void DecisionEngine::evaluateAllRules() {
    if (rules.empty()) return;
    
    // Ordenar regras por prioridade (maior prioridade primeiro)
    std::sort(rules.begin(), rules.end(), [](const DecisionRule& a, const DecisionRule& b) {
        return a.priority > b.priority;
    });
    
    for (auto& rule : rules) {
        if (!rule.enabled) continue;

        const bool levelRule = rule.condition.sensor_name == "water_level" ||
                               rule.condition.sensor_name.startsWith("level_");
        if (!rule.has_script && levelRule && chemical_busy_callback && chemical_busy_callback()) {
            static unsigned long lastLevelWaitLogMs = 0;
            const unsigned long nowMs = millis();
            if (nowMs - lastLevelWaitLogMs >= 5000UL) {
                lastLevelWaitLogMs = nowMs;
                Serial.printf("[DE] regla nivel espera quimica id=%s\n", rule.id.c_str());
            }
            continue;
        }

        // Mutex Auto pH: não executar ph_low_control quando Auto pH está ativo
        if (rule.id == "ph_low_control" && current_state.auto_ph_active) {
            continue;
        }
        
        // Verificar cooldown
        if (isInCooldown(rule)) continue;
        
        // Verificar limite por hora
        if (hasExceededHourlyLimit(rule)) continue;
        
        // Avaliar condição principal
        if (!evaluateCondition(rule.condition, current_state)) continue;
        
        // Verificar interlocks de segurança
        if (!checkSafetyConstraints(rule, current_state)) {
            total_safety_blocks++;
            logRuleExecution(rule.id, "BLOCKED_BY_SAFETY", false);
            continue;
        }
        
        // Executar ações (scripts sequenciais são tratados pelo ScriptRunner)
        if (rule.has_script) {
            continue;
        }
        if (dry_run_mode) {
            Serial.printf("🧪 [DRY-RUN] Executaria regra: %s\n", rule.name.c_str());
            for (const auto& action : rule.actions) {
                Serial.printf("   → Ação: %d no relé %d por %lu ms\n", 
                             action.type, action.target_relay, action.duration_ms);
            }
        } else {
            const bool ok = executeActions(rule.actions, rule.id);
            updateExecutionCounts(rule);
            total_actions_executed++;
            // Scripts secuenciales: gate lo maneja ScriptRunner (inicio→fin).
            // Reglas one-shot high-pri: no usar timer; dilución ya tiene su propio gate.
            logRuleExecution(rule.id, ok ? "EXECUTED" : "EXECUTED_FAIL", ok);
        }
        
        // Se trigger é on_change, marcar como executado
        if (rule.trigger_type == "on_change") {
            rule.currently_active = true;
        }
    }
}

bool DecisionEngine::evaluateCondition(const RuleCondition& condition, const SystemState& state) {
    bool result = false;
    
    switch (condition.type) {
        case SENSOR_COMPARE: {
            if (condition.sensor_name == "water_level") {
                result = evaluateWaterLevelCondition(condition, state);
            } else if (condition.sensor_name.startsWith("level_")) {
                result = evaluateDiscreteLevelCondition(condition, state);
            } else {
                float sensor_value = getSensorValue(condition.sensor_name, state);
                result = compareValues(sensor_value, condition.op, condition.value_min, condition.value_max);
            }
            break;
        }
        
        case RELAY_STATE: {
            if (condition.sensor_name.startsWith("relay_")) {
                int relay_id = condition.sensor_name.substring(6).toInt();
                if (relay_id >= 0 && relay_id < MAX_RELAYS) {
                    result = state.relay_states[relay_id] == (condition.value_min > 0);
                }
            }
            break;
        }
        
        case SYSTEM_STATUS: {
            if (condition.sensor_name == "wifi_connected") {
                result = state.wifi_connected == (condition.value_min > 0);
            } else if (condition.sensor_name == "water_level_ok") {
                result = state.water_level_ok == (condition.value_min > 0);
            } else if (condition.sensor_name == "free_heap") {
                result = compareValues(state.free_heap, condition.op, condition.value_min, condition.value_max);
            }
            break;
        }
        
        case TIME_WINDOW: {
            // Implementar lógica de janela de tempo
            // Por enquanto, sempre verdadeiro
            result = true;
            break;
        }
        
        case COMPOSITE: {
            if (condition.logic_operator == "AND") {
                result = true;
                for (const auto& sub_cond : condition.sub_conditions) {
                    if (!evaluateCondition(sub_cond, state)) {
                        result = false;
                        break;
                    }
                }
            } else if (condition.logic_operator == "OR") {
                result = false;
                for (const auto& sub_cond : condition.sub_conditions) {
                    if (evaluateCondition(sub_cond, state)) {
                        result = true;
                        break;
                    }
                }
            }
            break;
        }
    }
    
    return condition.negate ? !result : result;
}

bool DecisionEngine::checkSafetyConstraints(const DecisionRule& rule, const SystemState& state) {
    for (const auto& safety_check : rule.safety_checks) {
        if (!evaluateCondition(safety_check.condition, state)) {
            Serial.printf("🛡️ Safety check falhou: %s\n", safety_check.name.c_str());
            
            if (alert_callback) {
                alert_callback("Safety check failed: " + safety_check.error_message, safety_check.is_critical);
            }
            
            if (safety_check.is_critical) {
                Serial.println("🚨 SAFETY CRÍTICA - Parando todas as operações!");
                // Implementar parada de emergência
                return false;
            }
            return false;
        }
    }
    return true;
}

bool DecisionEngine::executeActions(const std::vector<RuleAction>& actions, const String& rule_id) {
    bool allOk = true;
    for (const auto& action : actions) {
        switch (action.type) {
            case RELAY_ON:
            case RELAY_OFF:
            case RELAY_PULSE:
            case RELAY_PWM:
                if (!executeRelayAction(action, rule_id)) {
                    allOk = false;
                }
                break;
                
            case SYSTEM_ALERT:
                executeSystemAlert(action, rule_id);
                break;
                
            case LOG_EVENT:
                executeLogEvent(action, rule_id);
                break;
                
            case SUPABASE_UPDATE:
                // Implementar atualização Supabase
                if (log_callback) {
                    log_callback("SUPABASE_UPDATE", "Rule: " + rule_id + " - " + action.message);
                }
                break;
        }
    }
    return allOk;
}

// ===== MÉTODOS AUXILIARES =====
float DecisionEngine::getSensorValue(const String& sensor_name, const SystemState& state) {
    if (sensor_name == "ph") return state.ph;
    if (sensor_name == "tds" || sensor_name == "ec") return state.ec;
    if (sensor_name == "temp_water") return state.temp_water;
    if (sensor_name == "temp_environment") return state.temp_environment;
    if (sensor_name == "humidity") return state.humidity;
    if (sensor_name == "uptime") return state.uptime / 1000.0; // em segundos
    if (sensor_name == "free_heap") return state.free_heap;
    
    return 0.0;
}

bool DecisionEngine::compareValues(float sensor_value, CompareOperator op, float target_min, float target_max) {
    switch (op) {
        case OP_LESS_THAN: return sensor_value < target_min;
        case OP_LESS_EQUAL: return sensor_value <= target_min;
        case OP_GREATER_THAN: return sensor_value > target_min;
        case OP_GREATER_EQUAL: return sensor_value >= target_min;
        case OP_EQUAL: return abs(sensor_value - target_min) < 0.01;
        case OP_NOT_EQUAL: return abs(sensor_value - target_min) >= 0.01;
        case OP_BETWEEN: return sensor_value >= target_min && sensor_value <= target_max;
        case OP_OUTSIDE: return sensor_value < target_min || sensor_value > target_max;
        default: return false;
    }
}

void DecisionEngine::notifyRuleExecutedMirror(const RuleAction& action, const String& rule_id,
                                              bool success, const String& slave_mac,
                                              uint32_t espnow_id) {
    if (!rule_executed_mirror_callback) {
        return;
    }

    RuleExecutedMirrorEvent event;
    event.rule_id = rule_id;
    event.relay_index = action.target_relay;
    event.success = success;
    event.duration_sec = static_cast<uint32_t>(action.duration_ms / 1000UL);
    event.slave_mac = slave_mac;
    event.espnow_id = espnow_id;

    const bool state = (action.type == RELAY_ON || action.type == RELAY_PULSE);
    event.current_state = state;
    if (action.type == RELAY_PULSE) {
        event.action = "toggle";
    } else {
        event.action = state ? "on" : "off";
    }

    rule_executed_mirror_callback(event, rule_executed_mirror_user_data);
}

void DecisionEngine::requestRuleAckTicket(const RuleAction& action, const String& rule_id,
                                          const String& slave_mac, uint32_t espnow_id) {
    if (!rule_ack_ticket_callback || espnow_id == 0) {
        notifyRuleExecutedMirror(action, rule_id, true, slave_mac, espnow_id);
        return;
    }

    RuleExecutedMirrorEvent pending;
    pending.rule_id = rule_id;
    pending.relay_index = action.target_relay;
    pending.success = true;
    pending.duration_sec = static_cast<uint32_t>(action.duration_ms / 1000UL);
    pending.slave_mac = slave_mac;
    pending.espnow_id = espnow_id;
    const bool state = (action.type == RELAY_ON || action.type == RELAY_PULSE);
    pending.current_state = state;
    if (action.type == RELAY_PULSE) {
        pending.action = "toggle";
    } else {
        pending.action = state ? "on" : "off";
    }
    rule_ack_ticket_callback(pending, rule_ack_ticket_user_data);
}

String DecisionEngine::sanitizeDeviceIdOrMac(const String& raw) {
    String s = raw;
    s.trim();
    if (s.isEmpty() || s.equalsIgnoreCase("local") || s.equalsIgnoreCase("MASTER")) {
        return s;
    }
    s.toUpperCase();
    s.replace("-", ":");
    // Colapsa "::" / ":::" residual (tipagem/JSON corrompido)
    while (s.indexOf("::") >= 0) {
        s.replace("::", ":");
    }
    return s;
}

bool DecisionEngine::executeRelayAction(const RuleAction& action, const String& rule_id,
                                        RelayOwner owner) {
    const uint32_t heapBefore = ESP.getFreeHeap();
    bool state = (action.type == RELAY_ON || action.type == RELAY_PULSE);
    String actionStr = state ? "on" : "off";
    if (action.type == RELAY_PULSE) {
        actionStr = "toggle";
    }
    const uint32_t durationSec = action.duration_ms / 1000;
    const String targetId = sanitizeDeviceIdOrMac(action.target_device_id);

    if (targetId.isEmpty() || targetId.equalsIgnoreCase("local") || targetId.equalsIgnoreCase("MASTER")) {
        if (action.target_relay < 0 || action.target_relay >= MAX_RELAYS) {
            Serial.printf("⚠️ [LOCAL] Relé %d inválido (regra: %s)\n",
                          action.target_relay, rule_id.c_str());
            notifyRuleExecutedMirror(action, rule_id, false, "");
            return finishRuleActuation(rule_id, actionStr.c_str(), action.target_relay, heapBefore, false);
        }
        if (relayCoordinator) {
            const bool ok = relayCoordinator->actuateLocal(
                owner,
                action.target_relay,
                actionStr,
                (int)durationSec,
                rule_id.c_str());
            Serial.printf("⚡ [LOCAL/COORD] Relé %d: %s por %lu ms (regra: %s) owner=%s ok=%d\n",
                action.target_relay, state ? "ON" : "OFF", action.duration_ms, rule_id.c_str(),
                relayOwnerName(owner), ok ? 1 : 0);
            notifyRuleExecutedMirror(action, rule_id, ok, "");
            return finishRuleActuation(rule_id, actionStr.c_str(), action.target_relay, heapBefore, ok);
        } else if (relay_control_callback) {
            relay_control_callback(action.target_relay, state, action.duration_ms);
            Serial.printf("⚡ [LOCAL] Relé %d: %s por %lu ms (regra: %s)\n",
                action.target_relay, state ? "ON" : "OFF", action.duration_ms, rule_id.c_str());
            notifyRuleExecutedMirror(action, rule_id, true, "");
            return finishRuleActuation(rule_id, actionStr.c_str(), action.target_relay, heapBefore, true);
        } else {
            notifyRuleExecutedMirror(action, rule_id, false, "");
            return finishRuleActuation(rule_id, actionStr.c_str(), action.target_relay, heapBefore, false);
        }
    }

    if (!relayCoordinator) {
        Serial.printf("⚠️ [REMOTO] RelayCoordinator ausente — no bypass ESP-NOW (regra: %s device=%s)\n",
            rule_id.c_str(), targetId.c_str());
        notifyRuleExecutedMirror(action, rule_id, false, "");
        return finishRuleActuation(rule_id, actionStr.c_str(), action.target_relay, heapBefore, false);
    }

    if (!masterManager) {
        Serial.printf("⚠️ [REMOTO] MasterSlaveManager não disponível - device_id=%s relay=%d (regra: %s)\n",
            targetId.c_str(), action.target_relay, rule_id.c_str());
        notifyRuleExecutedMirror(action, rule_id, false, "");
        return finishRuleActuation(rule_id, actionStr.c_str(), action.target_relay, heapBefore, false);
    }

    uint8_t resolvedMac[6] = {0};
    bool macFound = false;
    masterManager->forEachTrustedSlave([&](const TrustedSlave& slave) {
        if (macFound) {
            return;
        }
        if (slave.deviceName == targetId ||
            slave.deviceName.equalsIgnoreCase(targetId)) {
            memcpy(resolvedMac, slave.macAddress, 6);
            macFound = true;
        }
    });

    if (!macFound) {
        // También aceptar MAC literal en target_device_id
        int values[6];
        if (sscanf(targetId.c_str(), "%x:%x:%x:%x:%x:%x",
                   &values[0], &values[1], &values[2], &values[3], &values[4], &values[5]) == 6) {
            for (int i = 0; i < 6; i++) {
                resolvedMac[i] = (uint8_t)values[i];
            }
            macFound = true;
        }
    }

    if (!macFound) {
        Serial.printf("⚠️ [REMOTO] Slave '%s' não encontrado (regra: %s)\n",
            targetId.c_str(), rule_id.c_str());
        notifyRuleExecutedMirror(action, rule_id, false, "");
        return finishRuleActuation(rule_id, actionStr.c_str(), action.target_relay, heapBefore, false);
    }

    const uint8_t* targetMac = resolvedMac;

    char macStr[18];
    snprintf(macStr, sizeof(macStr), "%02X:%02X:%02X:%02X:%02X:%02X",
             targetMac[0], targetMac[1], targetMac[2], targetMac[3], targetMac[4], targetMac[5]);

    // Seed tipagem NVS a partir da regra de recirculação (SAFETY precisa de circ_slave_mac)
    if (relayCoordinator && !relayCoordinator->isCirculationConfigured() &&
        (rule_id == "fn_recirculacao_continua" || rule_id == "fn_circulation")) {
        relayCoordinator->setCirculationTarget(targetMac, action.target_relay);
        Serial.printf("[CIRC] tipagem seeded from rule %s → %s R%d\n",
                      rule_id.c_str(), macStr, action.target_relay);
    }

    const uint32_t espNowId = relayCoordinator->actuateSlave(
        owner,
        targetMac,
        action.target_relay,
        actionStr,
        (int)durationSec,
        0,
        0,
        "",
        rule_id.c_str());
    const bool success = espNowId > 0;

    if (success) {
        Serial.printf("✅ [REMOTO] device_id=%s relay=%d: %s por %lu ms (regra: %s) owner=%s esp=%u\n",
            targetId.c_str(), action.target_relay,
            actionStr.c_str(), action.duration_ms, rule_id.c_str(), relayOwnerName(owner),
            (unsigned)espNowId);
        requestRuleAckTicket(action, rule_id, String(macStr), espNowId);
    } else {
        Serial.printf("❌ [REMOTO] Falha/deny - device_id=%s relay=%d (regra: %s) owner=%s reason=%s\n",
            targetId.c_str(), action.target_relay, rule_id.c_str(),
            relayOwnerName(owner),
            relayDenyReasonName(relayCoordinator->lastDenyReason()));
        notifyRuleExecutedMirror(action, rule_id, false, String(macStr), 0);
    }
    return finishRuleActuation(rule_id, actionStr.c_str(), action.target_relay, heapBefore, success);
}

void DecisionEngine::executeSystemAlert(const RuleAction& action, const String& rule_id) {
    if (alert_callback) {
        alert_callback(action.message, false);
        Serial.printf("🔔 Alerta: %s (regra: %s)\n", action.message.c_str(), rule_id.c_str());
    }
}

void DecisionEngine::executeLogEvent(const RuleAction& action, const String& rule_id) {
    if (log_callback) {
        log_callback("RULE_EVENT", "Rule: " + rule_id + " - " + action.message);
    }
    Serial.printf("📝 Log: %s (regra: %s)\n", action.message.c_str(), rule_id.c_str());
}

bool DecisionEngine::isInCooldown(const DecisionRule& rule) {
    if (rule.cooldown_ms == 0) return false;
    // last_execution==0 → nunca executou; não bloquear os primeiros cooldown_ms após boot
    if (rule.last_execution == 0) return false;
    return (millis() - rule.last_execution) < rule.cooldown_ms;
}

bool DecisionEngine::hasExceededHourlyLimit(const DecisionRule& rule) {
    if (rule.max_executions_per_hour == 0) return false;
    
    // Reset contador a cada hora
    unsigned long current_hour = millis() / 3600000; // Hora atual
    if (current_hour != rule.hour_reset_time) {
        const_cast<DecisionRule&>(rule).execution_count_hour = 0;
        const_cast<DecisionRule&>(rule).hour_reset_time = current_hour;
    }
    
    return rule.execution_count_hour >= rule.max_executions_per_hour;
}

void DecisionEngine::updateExecutionCounts(DecisionRule& rule) {
    rule.last_execution = millis();
    rule.execution_count_hour++;
}

void DecisionEngine::logRuleExecution(const String& rule_id, const String& action, bool success) {
    if (log_callback) {
        String log_data = "Rule: " + rule_id + ", Action: " + action + ", Success: " + (success ? "true" : "false");
        log_callback("RULE_EXECUTION", log_data);
    }
}

// ===== VALIDAÇÃO =====
bool DecisionEngine::validateRule(const DecisionRule& rule, String& error_message) {
    if (rule.id.isEmpty()) {
        error_message = "ID da regra não pode estar vazio";
        return false;
    }
    
    if (rule.name.isEmpty()) {
        error_message = "Nome da regra não pode estar vazio";
        return false;
    }
    
    if (rule.priority < 0 || rule.priority > 100) {
        error_message = "Prioridade deve estar entre 0 e 100";
        return false;
    }
    
    if (rule.actions.empty() && !rule.has_script) {
        error_message = "Regra deve ter pelo menos uma ação";
        return false;
    }
    
    // Validar ações
    for (const auto& action : rule.actions) {
        if (action.type == RELAY_ON || action.type == RELAY_OFF || 
            action.type == RELAY_PULSE || action.type == RELAY_PWM) {
            if (action.target_relay < 0 || action.target_relay >= MAX_RELAYS) {
                error_message = "ID do relé inválido: " + String(action.target_relay);
                return false;
            }
        }
        
        if (action.type == RELAY_PULSE && action.duration_ms == 0) {
            error_message = "Ação PULSE deve ter duração > 0";
            return false;
        }
    }
    
    return true;
}

// ===== SERIALIZAÇÃO JSON =====
namespace {

const char* conditionTypeToString(ConditionType type) {
    switch (type) {
        case SENSOR_COMPARE: return "SENSOR_COMPARE";
        case TIME_WINDOW: return "TIME_WINDOW";
        case RELAY_STATE: return "RELAY_STATE";
        case SYSTEM_STATUS: return "SYSTEM_STATUS";
        case COMPOSITE: return "COMPOSITE";
        default: return "SENSOR_COMPARE";
    }
}

ConditionType parseConditionType(const JsonVariant& value) {
    if (value.is<int>()) {
        const int v = value.as<int>();
        if (v >= SENSOR_COMPARE && v <= COMPOSITE) {
            return static_cast<ConditionType>(v);
        }
    }
    const char* s = value.as<const char*>();
    if (!s) return SENSOR_COMPARE;
    if (strcasecmp(s, "SENSOR_COMPARE") == 0 || strcasecmp(s, "sensor_compare") == 0) return SENSOR_COMPARE;
    if (strcasecmp(s, "TIME_WINDOW") == 0 || strcasecmp(s, "time_window") == 0) return TIME_WINDOW;
    if (strcasecmp(s, "RELAY_STATE") == 0 || strcasecmp(s, "relay_state") == 0) return RELAY_STATE;
    if (strcasecmp(s, "SYSTEM_STATUS") == 0 || strcasecmp(s, "system_status") == 0) return SYSTEM_STATUS;
    if (strcasecmp(s, "COMPOSITE") == 0 || strcasecmp(s, "composite") == 0) return COMPOSITE;
    return SENSOR_COMPARE;
}

const char* compareOperatorToString(CompareOperator op) {
    switch (op) {
        case OP_LESS_THAN: return "OP_LESS_THAN";
        case OP_LESS_EQUAL: return "OP_LESS_EQUAL";
        case OP_GREATER_THAN: return "OP_GREATER_THAN";
        case OP_GREATER_EQUAL: return "OP_GREATER_EQUAL";
        case OP_EQUAL: return "OP_EQUAL";
        case OP_NOT_EQUAL: return "OP_NOT_EQUAL";
        case OP_BETWEEN: return "OP_BETWEEN";
        case OP_OUTSIDE: return "OP_OUTSIDE";
        default: return "OP_GREATER_THAN";
    }
}

CompareOperator parseCompareOperator(const JsonVariant& value) {
    if (value.is<int>()) {
        const int v = value.as<int>();
        if (v >= OP_LESS_THAN && v <= OP_OUTSIDE) {
            return static_cast<CompareOperator>(v);
        }
    }
    const char* s = value.as<const char*>();
    if (!s) return OP_GREATER_THAN;
    if (strcmp(s, "<") == 0 || strcasecmp(s, "OP_LESS_THAN") == 0 || strcasecmp(s, "less_than") == 0) return OP_LESS_THAN;
    if (strcmp(s, "<=") == 0 || strcasecmp(s, "OP_LESS_EQUAL") == 0 || strcasecmp(s, "less_equal") == 0) return OP_LESS_EQUAL;
    if (strcmp(s, ">") == 0 || strcasecmp(s, "OP_GREATER_THAN") == 0 || strcasecmp(s, "greater_than") == 0) return OP_GREATER_THAN;
    if (strcmp(s, ">=") == 0 || strcasecmp(s, "OP_GREATER_EQUAL") == 0 || strcasecmp(s, "greater_equal") == 0) return OP_GREATER_EQUAL;
    if (strcmp(s, "==") == 0 || strcasecmp(s, "OP_EQUAL") == 0 || strcasecmp(s, "equal") == 0) return OP_EQUAL;
    if (strcmp(s, "!=") == 0 || strcasecmp(s, "OP_NOT_EQUAL") == 0 || strcasecmp(s, "not_equal") == 0) return OP_NOT_EQUAL;
    if (strcasecmp(s, "OP_BETWEEN") == 0 || strcasecmp(s, "between") == 0) return OP_BETWEEN;
    if (strcasecmp(s, "OP_OUTSIDE") == 0 || strcasecmp(s, "outside") == 0) return OP_OUTSIDE;
    return OP_GREATER_THAN;
}

const char* actionTypeToString(ActionType type) {
    switch (type) {
        case RELAY_ON: return "RELAY_ON";
        case RELAY_OFF: return "RELAY_OFF";
        case RELAY_PULSE: return "RELAY_PULSE";
        case RELAY_PWM: return "RELAY_PWM";
        case SYSTEM_ALERT: return "SYSTEM_ALERT";
        case LOG_EVENT: return "LOG_EVENT";
        case SUPABASE_UPDATE: return "SUPABASE_UPDATE";
        default: return "RELAY_ON";
    }
}

ActionType parseActionType(const JsonVariant& value) {
    if (value.is<int>()) {
        const int v = value.as<int>();
        if (v >= RELAY_ON && v <= SUPABASE_UPDATE) {
            return static_cast<ActionType>(v);
        }
    }
    const char* s = value.as<const char*>();
    if (!s) return RELAY_ON;
    if (strcasecmp(s, "RELAY_ON") == 0 || strcasecmp(s, "relay_on") == 0) return RELAY_ON;
    if (strcasecmp(s, "RELAY_OFF") == 0 || strcasecmp(s, "relay_off") == 0) return RELAY_OFF;
    if (strcasecmp(s, "RELAY_PULSE") == 0 || strcasecmp(s, "relay_pulse") == 0) return RELAY_PULSE;
    if (strcasecmp(s, "RELAY_PWM") == 0 || strcasecmp(s, "relay_pwm") == 0) return RELAY_PWM;
    if (strcasecmp(s, "SYSTEM_ALERT") == 0 || strcasecmp(s, "system_alert") == 0) return SYSTEM_ALERT;
    if (strcasecmp(s, "LOG_EVENT") == 0 || strcasecmp(s, "log_event") == 0) return LOG_EVENT;
    if (strcasecmp(s, "SUPABASE_UPDATE") == 0 || strcasecmp(s, "supabase_update") == 0) return SUPABASE_UPDATE;
    return RELAY_ON;
}

}  // namespace

bool DecisionEngine::parseConditionFromJSON(const JsonObject& json_cond, RuleCondition& condition) {
    if (json_cond.isNull()) return false;

    if (json_cond.containsKey("type")) {
        condition.type = parseConditionType(json_cond["type"]);
    }
    if (json_cond.containsKey("sensor_name")) {
        condition.sensor_name = json_cond["sensor_name"].as<String>();
    } else if (json_cond.containsKey("sensor")) {
        condition.sensor_name = json_cond["sensor"].as<String>();
    }
    if (json_cond.containsKey("op")) {
        condition.op = parseCompareOperator(json_cond["op"]);
    } else if (json_cond.containsKey("operator")) {
        condition.op = parseCompareOperator(json_cond["operator"]);
    }
    if (json_cond.containsKey("value_min")) {
        condition.value_min = json_cond["value_min"];
    } else if (json_cond.containsKey("value")) {
        condition.value_min = json_cond["value"];
    }
    if (json_cond.containsKey("value_max")) {
        condition.value_max = json_cond["value_max"];
    }
    if (json_cond.containsKey("string_value")) {
        condition.string_value = json_cond["string_value"].as<String>();
    }
    if (json_cond.containsKey("negate")) {
        condition.negate = json_cond["negate"];
    }
    if (json_cond.containsKey("logic_operator")) {
        condition.logic_operator = json_cond["logic_operator"].as<String>();
    }

    condition.sub_conditions.clear();
    if (json_cond.containsKey("sub_conditions")) {
        for (JsonObject sub_json : json_cond["sub_conditions"].as<JsonArray>()) {
            RuleCondition sub;
            if (parseConditionFromJSON(sub_json, sub)) {
                condition.sub_conditions.push_back(sub);
            }
        }
    }

    return !condition.sensor_name.isEmpty() || condition.type == COMPOSITE || condition.type == TIME_WINDOW;
}

void DecisionEngine::conditionToJSON(const RuleCondition& condition, JsonObject& out, JsonDocument& doc) {
    out["type"] = conditionTypeToString(condition.type);
    out["sensor_name"] = condition.sensor_name;
    out["op"] = compareOperatorToString(condition.op);
    out["value_min"] = condition.value_min;
    out["value_max"] = condition.value_max;
    out["string_value"] = condition.string_value;
    out["negate"] = condition.negate;
    out["logic_operator"] = condition.logic_operator;

    JsonArray sub_array = out.createNestedArray("sub_conditions");
    for (const auto& sub : condition.sub_conditions) {
        JsonObject sub_json = sub_array.createNestedObject();
        conditionToJSON(sub, sub_json, doc);
    }
}

bool DecisionEngine::parseActionFromJSON(const JsonObject& json_action, RuleAction& action) {
    if (json_action.isNull()) return false;

    if (json_action.containsKey("type")) {
        action.type = parseActionType(json_action["type"]);
    }
    if (json_action.containsKey("target_relay")) {
        action.target_relay = json_action["target_relay"];
    } else if (json_action.containsKey("relay_number")) {
        action.target_relay = json_action["relay_number"];
    } else if (json_action.containsKey("relay_ids")) {
        JsonArray relay_ids = json_action["relay_ids"].as<JsonArray>();
        if (!relay_ids.isNull() && relay_ids.size() > 0) {
            action.target_relay = relay_ids[0];
        }
    }
    if (json_action.containsKey("target_device_id")) {
        action.target_device_id = sanitizeDeviceIdOrMac(json_action["target_device_id"].as<String>());
    }
    if (json_action.containsKey("duration_ms")) {
        action.duration_ms = json_action["duration_ms"];
    } else if (json_action.containsKey("duration")) {
        action.duration_ms = static_cast<unsigned long>(json_action["duration"].as<unsigned long>()) * 1000UL;
    } else if (json_action.containsKey("duration_seconds")) {
        action.duration_ms = static_cast<unsigned long>(json_action["duration_seconds"].as<unsigned long>()) * 1000UL;
    }
    if (json_action.containsKey("value")) {
        action.value = json_action["value"];
    }
    if (json_action.containsKey("message")) {
        action.message = json_action["message"].as<String>();
    }
    if (json_action.containsKey("repeat")) {
        action.repeat = json_action["repeat"];
    }
    if (json_action.containsKey("repeat_interval_ms")) {
        action.repeat_interval_ms = json_action["repeat_interval_ms"];
    }

    return true;
}

void DecisionEngine::actionToJSON(const RuleAction& action, JsonObject& out, JsonDocument& doc) {
    (void)doc;
    out["type"] = actionTypeToString(action.type);
    out["target_relay"] = action.target_relay;
    out["target_device_id"] = action.target_device_id;
    out["duration_ms"] = action.duration_ms;
    out["value"] = action.value;
    out["message"] = action.message;
    out["repeat"] = action.repeat;
    out["repeat_interval_ms"] = action.repeat_interval_ms;
}

bool DecisionEngine::parseRuleFromJSON(const JsonObject& json_rule, DecisionRule& rule) {
    if (json_rule.isNull()) return false;

    if (json_rule.containsKey("id")) {
        rule.id = json_rule["id"].as<String>();
    } else if (json_rule.containsKey("rule_id")) {
        rule.id = json_rule["rule_id"].as<String>();
    }
    if (json_rule.containsKey("name")) {
        rule.name = json_rule["name"].as<String>();
    } else if (json_rule.containsKey("rule_name")) {
        rule.name = json_rule["rule_name"].as<String>();
    }
    if (json_rule.containsKey("description")) {
        rule.description = json_rule["description"].as<String>();
    } else if (json_rule.containsKey("rule_description")) {
        rule.description = json_rule["rule_description"].as<String>();
    }
    if (json_rule.containsKey("enabled")) {
        rule.enabled = json_rule["enabled"];
    }
    if (json_rule.containsKey("priority")) {
        rule.priority = json_rule["priority"];
    }
    if (json_rule.containsKey("trigger_type")) {
        rule.trigger_type = json_rule["trigger_type"].as<String>();
    }
    if (json_rule.containsKey("trigger_interval_ms")) {
        rule.trigger_interval_ms = json_rule["trigger_interval_ms"];
    }
    if (json_rule.containsKey("cooldown_ms")) {
        rule.cooldown_ms = json_rule["cooldown_ms"];
    }
    if (json_rule.containsKey("max_executions_per_hour")) {
        rule.max_executions_per_hour = json_rule["max_executions_per_hour"];
    }

    rule.actions.clear();
    rule.safety_checks.clear();

    // rule_json pode ser objeto, string JSON, ou ausente.
    // SPIFFS plano no trae rule_json: no reservar 24 KB en cada regla.
    // Si rule_json existe y no se abre, NO usar el sobre: el sobre no tiene actions.
    size_t nestedCap = 0;
    const char* nestedRaw = nullptr;
    if (json_rule.containsKey("rule_json")) {
        JsonVariant rjPeek = json_rule["rule_json"];
        if (rjPeek.is<const char*>() || rjPeek.is<String>()) {
            nestedRaw = rjPeek.as<const char*>();
            if (nestedRaw && nestedRaw[0]) {
                nestedCap = nestedRuleJsonCapacity(strlen(nestedRaw));
            }
        }
    }
    DynamicJsonDocument nestedRuleJson(nestedCap);
    JsonObject rule_body = json_rule;
    if (json_rule.containsKey("rule_json")) {
        JsonVariant rj = json_rule["rule_json"];
        if (rj.is<JsonObject>()) {
            JsonObject obj = rj.as<JsonObject>();
            if (obj.isNull()) {
                Serial.println("❌ [DE] parseRule: rule_json objeto nulo (heap/JSON?)");
                return false;
            }
            rule_body = obj;
        } else if (rj.is<const char*>() || rj.is<String>()) {
            if (!nestedRaw || !nestedRaw[0]) {
                Serial.println("❌ [DE] parseRule: rule_json string vacía");
                return false;
            }
            if (nestedRuleJson.capacity() == 0) {
                Serial.printf("❌ [DE] parseRule: rule_json string sin heap cap=%u maxAlloc=%u\n",
                              static_cast<unsigned>(nestedCap),
                              static_cast<unsigned>(ESP.getMaxAllocHeap()));
                return false;
            }
            DeserializationError nestErr = deserializeJson(nestedRuleJson, nestedRaw);
            if (nestErr || nestedRuleJson.overflowed()) {
                Serial.printf("❌ [DE] parseRule: rule_json string parse: %s overflow=%d\n",
                              nestErr.c_str(), nestedRuleJson.overflowed() ? 1 : 0);
                return false;
            }
            rule_body = nestedRuleJson.as<JsonObject>();
            if (rule_body.isNull()) {
                Serial.println("❌ [DE] parseRule: rule_json string no es objeto");
                return false;
            }
        } else {
            Serial.println("❌ [DE] parseRule: rule_json tipo no soportado");
            return false;
        }
    }

    if (rule_body.isNull()) {
        Serial.println("❌ [DE] parseRule: rule_body null");
        return false;
    }

    bool gotCondition = false;

    if (rule_body.containsKey("condition")) {
        JsonObject condObj = rule_body["condition"].as<JsonObject>();
        if (!condObj.isNull() && parseConditionFromJSON(condObj, rule.condition)) {
            gotCondition = true;
        }
    }

    if (!gotCondition && rule_body.containsKey("conditions")) {
        JsonVariant conditions = rule_body["conditions"];
        if (conditions.is<JsonArray>()) {
            JsonArray cond_array = conditions.as<JsonArray>();
            if (cond_array.size() == 0) {
                // conditions:[] legado / UI — ignorar e cair nos fallbacks (condition top / script / actions)
                Serial.println("ℹ️ [DE] parseRule: conditions[] vazio — fallback");
            } else if (cond_array.size() == 1) {
                if (parseConditionFromJSON(cond_array[0].as<JsonObject>(), rule.condition)) {
                    gotCondition = true;
                } else {
                    Serial.println("❌ [DE] parseRule: conditions[0] inválida");
                    return false;
                }
            } else {
                rule.condition.type = COMPOSITE;
                rule.condition.logic_operator = "AND";
                for (JsonObject cond_json : cond_array) {
                    RuleCondition sub;
                    if (parseConditionFromJSON(cond_json, sub)) {
                        rule.condition.sub_conditions.push_back(sub);
                    }
                }
                gotCondition = true;
            }
        } else if (conditions.is<JsonObject>()) {
            if (parseConditionFromJSON(conditions.as<JsonObject>(), rule.condition)) {
                gotCondition = true;
            } else {
                Serial.println("❌ [DE] parseRule: conditions objeto inválido");
                return false;
            }
        }
    }

    if (!gotCondition && json_rule.containsKey("condition")) {
        JsonObject topCond = json_rule["condition"].as<JsonObject>();
        if (!topCond.isNull() && parseConditionFromJSON(topCond, rule.condition)) {
            gotCondition = true;
        }
    }

    if (!gotCondition && rule_body.containsKey("script")) {
        JsonObject scriptCheck = rule_body["script"].as<JsonObject>();
        if (!scriptCheck.isNull() && scriptCheck.containsKey("instructions")) {
            rule.condition.type = TIME_WINDOW;
            rule.condition.sensor_name = "time_window";
            gotCondition = true;
        }
    }

    // fn_recirculacao: às vezes só actions + conditions:[] — TIME_WINDOW implícito
    if (!gotCondition) {
        const bool hasActions =
            (rule_body.containsKey("actions") && rule_body["actions"].is<JsonArray>() &&
             rule_body["actions"].as<JsonArray>().size() > 0) ||
            (json_rule.containsKey("actions") && json_rule["actions"].is<JsonArray>() &&
             json_rule["actions"].as<JsonArray>().size() > 0);
        if (hasActions) {
            rule.condition.type = TIME_WINDOW;
            rule.condition.sensor_name = "time_window";
            gotCondition = true;
            Serial.println("ℹ️ [DE] parseRule: TIME_WINDOW implícito (só actions)");
        }
    }

    if (!gotCondition) {
        Serial.printf(
            "❌ [DE] parseRule: sem condition/conditions/script/actions id=%s body_cond=%d body_actions=%d\n",
            rule.id.c_str(),
            rule_body.containsKey("condition") ? 1 : 0,
            rule_body.containsKey("actions") ? 1 : 0);
        return false;
    }

    JsonArray actions_array;
    if (rule_body.containsKey("actions")) {
        actions_array = rule_body["actions"].as<JsonArray>();
    } else if (json_rule.containsKey("actions")) {
        actions_array = json_rule["actions"].as<JsonArray>();
    }

    if (!actions_array.isNull()) {
        for (JsonObject action_json : actions_array) {
            RuleAction action;
            if (parseActionFromJSON(action_json, action)) {
                rule.actions.push_back(action);
            }
        }
    }

    JsonArray safety_array;
    if (rule_body.containsKey("safety_checks")) {
        safety_array = rule_body["safety_checks"].as<JsonArray>();
    } else if (json_rule.containsKey("safety_checks")) {
        safety_array = json_rule["safety_checks"].as<JsonArray>();
    }

    if (!safety_array.isNull()) {
        for (JsonObject safety_json : safety_array) {
            SafetyCheck safety;
            safety.name = safety_json["name"] | "";
            safety.error_message = safety_json["error_message"] | "";
            safety.is_critical = safety_json["is_critical"] | false;
            if (safety_json.containsKey("condition")) {
                parseConditionFromJSON(safety_json["condition"].as<JsonObject>(), safety.condition);
            }
            rule.safety_checks.push_back(safety);
        }
    }

    if (rule_body.containsKey("interval_between_executions")) {
        rule.cooldown_ms = static_cast<unsigned long>(rule_body["interval_between_executions"].as<unsigned long>()) * 1000UL;
    }
    if (rule_body.containsKey("priority") && !json_rule.containsKey("priority")) {
        rule.priority = rule_body["priority"];
    }

    rule.has_script = false;
    rule.script_json = "";
    rule.fsm_json = "";
    rule.procedure_triggers_json = "";
    JsonObject fsmPersist = rule_body["fsm"].as<JsonObject>();
    if (!fsmPersist.isNull()) {
        String fsmBlob;
        serializeJson(fsmPersist, fsmBlob);
        rule.fsm_json = fsmBlob;
    }
    JsonObject scriptObj = rule_body["script"].as<JsonObject>();
    if (!scriptObj.isNull() && scriptObj.containsKey("instructions")) {
        JsonArray scriptInstr = scriptObj["instructions"].as<JsonArray>();
        if (!scriptInstr.isNull() && scriptInstr.size() > 0) {
            rule.has_script = true;
            {
                String scriptBlob;
                serializeJson(scriptObj, scriptBlob);
                rule.script_json = scriptBlob;
            }
            rule.condition.type = TIME_WINDOW;
            rule.condition.sensor_name = "time_window";
            if (rule.trigger_type.isEmpty()) {
                rule.trigger_type = "scheduled";
            }
            JsonVariant triggers;
            if (json_rule.containsKey("procedure_triggers")) {
                triggers = json_rule["procedure_triggers"];
            } else if (rule_body.containsKey("procedure_triggers")) {
                triggers = rule_body["procedure_triggers"];
            } else if (rule_body.containsKey("triggers")) {
                triggers = rule_body["triggers"];
            }
            if (!triggers.isNull()) {
                String trigBlob;
                serializeJson(triggers, trigBlob);
                rule.procedure_triggers_json = trigBlob;
            }
            // Preferir Tank FSM (water_level while / fsm v2); si no, ScriptRunner legado.
            bool tankOk = TankProcedureFsmManager::instance().loadFromRuleJson(
                rule.id, rule.priority, rule.enabled, rule_body, triggers);
            // Envelope MQTT legado: script a veces en raíz del rule
            if (!tankOk && json_rule.containsKey("script")) {
                Serial.println("[PROC] retry load desde envelope rule.script");
                tankOk = TankProcedureFsmManager::instance().loadFromRuleJson(
                    rule.id, rule.priority, rule.enabled, json_rule, triggers);
            }
            // Si rule_body tiene fsm pero load falló por script, reintentar solo no aplica —
            // loadFromRuleJson ya prueba fsm antes que infer.
            if (tankOk) {
                ScriptRunnerManager::instance().removeByRuleId(rule.id);
            } else {
                TankProcedureFsmManager::instance().removeByRuleId(rule.id);
                // Si parece tanque water_level, NO caer a ScriptRunner (auto-start + relé mal).
                bool looksTank = !rule_body["fsm"].isNull();
                JsonObject scr = rule_body["script"].as<JsonObject>();
                if (scr.isNull()) {
                    scr = json_rule["script"].as<JsonObject>();
                }
                if (!looksTank && !scr.isNull()) {
                    JsonArray ia = scr["instructions"].as<JsonArray>();
                    if (!ia.isNull()) {
                        for (JsonObject ij : ia) {
                            String t = ij["type"] | "";
                            t.toLowerCase();
                            if (t != "while") {
                                continue;
                            }
                            JsonObject c = ij["condition"].as<JsonObject>();
                            String s = c["sensor"] | "";
                            s.toLowerCase();
                            if (s == "water_level") {
                                looksTank = true;
                                break;
                            }
                        }
                    }
                }
                if (looksTank) {
                    Serial.println(
                        "⚠️ [DE] Tank FSM infer falló — ScriptRunner NO cargado (evita auto-start)");
                } else {
                    ScriptRunnerManager::instance().loadFromRuleJson(
                        rule.id, rule.priority, rule_body, triggers);
                }
            }
        }
    }

    // FSM v2 sin script.instructions (solo bloque fsm)
    if (!rule.has_script) {
        JsonObject fsmOnly = rule_body["fsm"].as<JsonObject>();
        if (!fsmOnly.isNull()) {
            JsonVariant triggers;
            if (json_rule.containsKey("procedure_triggers")) {
                triggers = json_rule["procedure_triggers"];
            } else if (rule_body.containsKey("procedure_triggers")) {
                triggers = rule_body["procedure_triggers"];
            } else if (rule_body.containsKey("triggers")) {
                triggers = rule_body["triggers"];
            }
            if (TankProcedureFsmManager::instance().loadFromRuleJson(
                    rule.id, rule.priority, rule.enabled, rule_body, triggers)) {
                rule.has_script = true;
                rule.condition.type = TIME_WINDOW;
                rule.condition.sensor_name = "time_window";
                ScriptRunnerManager::instance().removeByRuleId(rule.id);
            }
        }
    }

    if (rule.id.isEmpty()) {
        Serial.println("❌ [DE] parseRule: id vazio");
        return false;
    }
    if (rule.actions.empty() && !rule.has_script) {
        Serial.printf("❌ [DE] parseRule: sem actions/script id=%s\n", rule.id.c_str());
        return false;
    }
    return true;
}

void DecisionEngine::ruleToJSON(const DecisionRule& rule, JsonObject& out, JsonDocument& doc) {
    out["id"] = rule.id;
    out["name"] = rule.name;
    out["description"] = rule.description;
    out["enabled"] = rule.enabled;
    out["priority"] = rule.priority;
    out["trigger_type"] = rule.trigger_type;
    out["trigger_interval_ms"] = rule.trigger_interval_ms;
    out["cooldown_ms"] = rule.cooldown_ms;
    out["max_executions_per_hour"] = rule.max_executions_per_hour;

    JsonObject condition_json = out.createNestedObject("condition");
    conditionToJSON(rule.condition, condition_json, doc);

    JsonArray actions_array = out.createNestedArray("actions");
    for (const auto& action : rule.actions) {
        JsonObject action_json = actions_array.createNestedObject();
        actionToJSON(action, action_json, doc);
    }

    if (!rule.safety_checks.empty()) {
        JsonArray safety_array = out.createNestedArray("safety_checks");
        for (const auto& safety : rule.safety_checks) {
            JsonObject safety_json = safety_array.createNestedObject();
            safety_json["name"] = safety.name;
            safety_json["error_message"] = safety.error_message;
            safety_json["is_critical"] = safety.is_critical;
            JsonObject safety_cond = safety_json.createNestedObject("condition");
            conditionToJSON(safety.condition, safety_cond, doc);
        }
    }

    // Persistir script sequencial (senão DRENO some no reboot / regrava SPIFFS)
    if (rule.has_script && rule.script_json.length() > 0) {
        // serialized() injeta JSON cru como objeto (evita cópia frágil entre docs)
        out["script"] = serialized(rule.script_json.c_str());
    }
    if (rule.fsm_json.length() > 0) {
        out["fsm"] = serialized(rule.fsm_json.c_str());
    }
    if (rule.procedure_triggers_json.length() > 0) {
        out["procedure_triggers"] = serialized(rule.procedure_triggers_json.c_str());
    }
}

// ===== ESTATÍSTICAS =====
void DecisionEngine::printStatistics() {
    Serial.println("\n📊 === ESTATÍSTICAS DO DECISION ENGINE ===");
    Serial.printf("🔄 Total de avaliações: %lu\n", total_evaluations);
    Serial.printf("⚡ Total de ações executadas: %lu\n", total_actions_executed);
    Serial.printf("🛡️ Total bloqueios de segurança: %lu\n", total_safety_blocks);
    Serial.printf("📋 Regras carregadas: %d\n", rules.size());
    Serial.printf("🧪 Modo dry-run: %s\n", dry_run_mode ? "ATIVADO" : "DESATIVADO");
    Serial.printf("⏱️ Intervalo de avaliação: %lu ms\n", evaluation_interval);
    Serial.println("============================================\n");
}

void DecisionEngine::printRuleStatus() {
    Serial.println("\n📋 === STATUS DAS REGRAS ===");
    for (const auto& rule : rules) {
        Serial.printf("🔹 %s (ID: %s)\n", rule.name.c_str(), rule.id.c_str());
        Serial.printf("   Status: %s | Prioridade: %d\n", 
                     rule.enabled ? "ATIVA" : "INATIVA", rule.priority);
        Serial.printf("   Execuções/hora: %lu/%lu\n", 
                     rule.execution_count_hour, rule.max_executions_per_hour);
        Serial.printf("   Última execução: %lu ms atrás\n", 
                     millis() - rule.last_execution);
    }
    Serial.println("==============================\n");
}

// ===== REGRAS PADRÃO =====
// Não inventar recirculação R6 / pH demo. Tipagem hidráulica + decision_rules
// (fn_circulation ao salvar bomba Atlas) são a fonte de verdade.
void DecisionEngine::createDefaultRules() {
    Serial.println("📋 Sem regras default embutidas — use tipagem hidráulica / decision_rules");
}
