#ifndef RESOURCE_TELEMETRY_H
#define RESOURCE_TELEMETRY_H

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdint.h>

/**
 * Telemetría de contención Master: heap + stack HWM/ahora + loop/s + reglas
 * + dosis locales + estado Auto EC/pH + mutex ESP-NOW + circulación.
 * Sin task propia — tick desde HydroSystemCore::loop / registro de handle en main.
 * Ver docs/handoffs/firmware/ESP32_MASTER_RESOURCE_MAP.md
 */
namespace ResourceTelemetry {

void setEspNowTaskHandle(TaskHandle_t handle);

/**
 * Contexto de red / dilución (cada HydroSystemCore::loop).
 * wifiConnected: WiFi.status() == WL_CONNECTED
 * slavesOnline: MasterSlaveManager::getOnlineSlaveCount() (0 si no hay manager)
 */
void setContext(bool mqttConnected, bool sslBusy, const char* dilPhase,
                bool wifiConnected, int slavesOnline);

/**
 * Estado hidro visible en [RES]: bombas locales ON, Auto EC/pH, circulación.
 * doseMask: "0" o "R1+R3" (relés 1-based del PCF2 del master).
 * circTyped/circMixOk: mismo par que MQTT circ=typed/mix.
 */
void setHydroState(const char* doseMask, const char* ecState, const char* phState,
                   bool circTyped, bool circMixOk);

/**
 * Un timeout de mutex (lista de slaves o mapeo de comandos).
 * Se cuenta aunque el serial suprima el log.
 */
void noteMutexTimeout();

/**
 * Tras ejecutar una actuación de regla (DecisionEngine).
 * deltaHeap = after - before (negativo = consumió RAM).
 */
void noteRuleFire(const char* ruleId, int32_t deltaHeap);

/**
 * Cuenta un tick de loop y, si toca, imprime [RES].
 * Llamar al final de HydroSystemCore::loop (o main si no hay core hidro).
 */
void tick();

}  // namespace ResourceTelemetry

#endif
