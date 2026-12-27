#ifndef MQTT_PROVISION_H
#define MQTT_PROVISION_H

#include <Arduino.h>

/** Pide a HIDROWAVE/Railway el alta MQTT de este Master. No loguea la clave. */
bool provisionMqttBrokerAccess();

/** Un intento, para reintento diferido en loop. */
bool provisionMqttBrokerAccessOnce();

#endif
