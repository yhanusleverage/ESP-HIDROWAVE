# Casos de canal Master ↔ Slave y cambio de canal del router

**Fecha:** 22 dic 2026  
**Estado:** lo hecho ahora está en firmware. La solución del cambio de canal del router es diseño, todavía sin implementar.  
**Repos:** `ESP-HIDROWAVE-main` (Master) · `ESPNOW-SLAVE-TASK-main` (Slave) · `HMI-INTERFACE-main` (botón Atlas)

Este handoff es el registro vigente. El antecedente de agosto está en [`HANDOFF_CHANNEL_SWITCH_URGENCIA.md`](HANDOFF_CHANNEL_SWITCH_URGENCIA.md). El contrato de provisioning estable sigue en [`HANDOFF_PROVISIONING_CREDS_STABLE.md`](HANDOFF_PROVISIONING_CREDS_STABLE.md).

---

## 1. Contrato que se mantiene

| Pieza | Regla |
|-------|--------|
| Canal **11** (`ESPNOW_CONFIG_CHANNEL`) | Solo encuentro y envío de credenciales |
| Canal **operativo** | Canal STA del Master (`WiFi.channel()` del router) |
| Slave | `SLAVE_JOIN_WIFI_AP=0`. No se une al AP. Las credenciales sirven para saltar al canal operativo |
| Credenciales con Slave ya sync en el mismo canal operativo | Solo ACK. Sin hop y sin `WiFi.begin` |
| NVS | Nunca persistir **11** como canal operativo |

El Slave arranca y permanece en el **11** hasta recibir credenciales. El canal operativo viejo de NVS no elige la radio en el boot.

---

## 2. Lo hecho ahora, caso por caso

### 2.1 Encendido juntos

1. Slave boot → radio en canal 11 → espera credenciales.
2. Master, con WiFi arriba, visita el 11 durante `ESPNOW_PROVISIONING_BURST_MS` (30 s), reintento ~4 s.
3. Si el hop al 11 falla con STA asociado (`hopToChannel(11) falhou: -1`), el Master suspende STA: desconecta WiFi, salta al 11, discovery + credenciales, espera ACK hasta 2 s, vuelve al canal operativo y reconecta WiFi (hasta 8 s).
4. Slave: ACK en el canal actual, guarda SSID/clave/canal operativo, salta al canal operativo solo por ESP-NOW.
5. Ambos quedan en el canal operativo: ping, relés, ACK.

Durante la suspensión STA, dilución espera (`radio en provisioning`) y MQTT cae. Al volver, WiFi y MQTT se recuperan.

### 2.2 Tras mucho tiempo encendidos

- Master y Slave operan en el canal STA con ping/pong.
- El Master rediscubre en el canal WiFi. Esa rediscovery no visita el 11.
- Si el Slave deja de oír al Master **90 s** (`ESPNOW_MASTER_LOST_RETURN_CONFIG_MS`), vuelve al canal 11 y espera credenciales otra vez.
- El Master, fuera de la ventana de 30 s, solo vuelve al 11 por rescate si la circulación está tipada y ese Slave lleva 90 s sin verse. Un burst, cooldown 5 min (`ESPNOW_LOST_SLAVE_RESCUE_COOLDOWN_MS`).

### 2.3 Slave enciende tarde

- El Slave queda en el 11.
- Pasados los 30 s de boot, el Master ya no visita el 11 por sí solo, salvo el rescate de circulación del punto 2.2.
- Un Slave que no es el de circulación, o que enciende cuando ese rescate está en cooldown, no se encuentra hasta el botón Atlas o un nuevo boot del Master.

### 2.4 Botón reconectar del hub Atlas

Hecho en firmware. El botón sustituye a Actualizar, en la misma esquina superior derecha.

| Paso | Dónde | Qué ocurre |
|------|--------|------------|
| Toque | [`HMI-INTERFACE-main/src/ui/screens/RelaysHubScreen.cpp`](../../../../HMI-INTERFACE-main/src/ui/screens/RelaysHubScreen.cpp) | Icono de flecha circular. Ignora un segundo toque 15 s. A los 12 s pide otra vez slaves y rules |
| UART | `MasterLink::requestAtlasReconnect()` | `{"t":"cmd","action":"atlas_reconnect"}` |
| Master UART | [`ESP-HIDROWAVE-main/src/HmiUartBridge.cpp`](../../../src/HmiUartBridge.cpp) | `requestProvisioningBurst()`. El ACK `ok` significa pedido aceptado |
| Radio | [`MasterSlaveManager::runProvisioningIfNeeded`](../../../src/MasterSlaveManager.cpp) | Log `[PROV] HMI reconnect — burst CONFIG`. Un burst, también fuera de la ventana de 30 s |

El burst es la misma visita de arranque: canal 11, credenciales con el canal operativo actual, vuelta al canal STA.

Bancada 22 dic 2026, Slave `14:33:5C:38:BF:60` ya en canal operativo 2:

- `atlas_reconnect` aceptado
- hop al 11 falló con STA arriba → STA suspend
- burst en 11, `payload_op=2`
- `creds-ack timeout (+2008ms)` — el Slave no estaba en el 11
- `[PROV] WiFi reconnect ok ch=2 (+2400ms)`
- al volver, ping/pong y ACK de relé otra vez
- `lastSeen=13s` justo después de la suspensión: ese es el hueco en que el Master estuvo fuera del canal operativo

El WiFi del Master volvió rápido. El tiempo de respuesta de relé, después de esa vuelta, siguió normal. Durante el salto el Slave del canal operativo no puede ser mandado.

### 2.5 Router cambia de canal — hoy

El Master sigue al AP. El Slave no se une al router, así que se queda en el canal operativo anterior. El enlace ESP-NOW se corta.

Hay un aviso previsto, y hoy no cierra el caso:

1. Cada 5 s (`ESPNOW_CHANNEL_POLL_MS`) [`checkStaChannelChange`](../../../src/EspNowChannelPolicy.cpp) compara `WiFi.channel()` con NVS `hidro_state` / `espnow_ch`.
2. Si difieren, log `[CHANNEL-SWITCH] old=… new=… hop_back=1` y [`sendChannelChangeNotification`](../../../src/ESPNowController.cpp): intenta saltar al canal viejo, envía `CHANNEL_CHANGE` (`0x10`) tres veces, vuelve al nuevo.
3. El Slave debería oír ese aviso y saltar.

Recuperación real hoy, si el aviso no llega:

1. Slave sigue en el canal viejo, sin oír al Master.
2. A los 90 s vuelve al 11.
3. El Master sigue en el canal nuevo. El rescate automático solo mira el Slave de circulación.
4. El botón Atlas puede encontrar al Slave **después** de que esté en el 11. Si el Slave todavía está en el canal viejo, el burst del 11 no lo oye.

---

## 3. Huecos actuales del cambio de canal

### 3.1 El canal nuevo se guarda demasiado pronto

En [`HydroSystemCore::loop`](../../../src/HydroSystemCore.cpp), `updateStatusLedFromWifi()` corre en cada vuelta, **antes** del poll de 5 s.

Al reconectar WiFi:

```2424:2428:ESP-HIDROWAVE-main/src/HydroSystemCore.cpp
    if (st == WL_CONNECTED) {
        if (previousWifi != -1 && previousWifi != WL_CONNECTED && masterManager &&
            !EspNowChannelPolicy::isProvisioningStaSuspendActive()) {
            masterManager->refreshEspNowPeersOnCurrentChannel();
            masterManager->saveEspNowLastChannel(WiFi.channel());
```

`refreshEspNowPeersOnCurrentChannel` también guarda el canal si no es 11. Cuando `checkStaChannelChange` lee NVS, `last == current` y no envía el aviso.

### 3.2 El hop al canal viejo choca con el STA asociado

`checkStaChannelChange` exige `WiFi.isConnected()`. Con STA asociado, el hop al 11 falló en bancada (`falhou: -1`). El mismo límite aplica al volver un momento al canal viejo. Si el hop falla, el aviso sale en el canal nuevo y el Slave, que sigue en el viejo, no lo oye.

`sendChannelChangeNotification` da éxito si el TX ESP-NOW sale. No espera ping del Slave. Si el TX sale, NVS pasa al canal nuevo y no hay reintento.

### 3.3 El Slave descarta `CHANNEL_CHANGE` en el camino de recepción activo

[`ESPNowBridge::begin`](../../../../ESPNOW-SLAVE-TASK-main/src/ESPNowBridge.cpp) registra `onDataReceived` **después** de `ESPNowController::begin`, y sustituye el callback.

En `ESPNowBridge::processReceivedMessage` no hay caso `CHANNEL_CHANGE`. Cae en `Tipo de mensagem ESP-NOW desconhecido`.

El manejador que sí hace hop, NVS y rebind de peers está en [`ESPNOW-SLAVE-TASK-main/src/ESPNowController.cpp`](../../../../ESPNOW-SLAVE-TASK-main/src/ESPNowController.cpp) (`case MessageType::CHANNEL_CHANGE`). Ese callback ya no recibe el paquete.

---

## 4. Solución nueva (diseño, sin implementar)

Objetivo: si el router cambia de canal, el Slave sigue al Master en segundos. Si el aviso se pierde, el encuentro por el 11 cierra el caso solo.

### 4.1 Camino rápido — aviso en el canal donde está el Slave

Cuando el Master reconecta y el canal STA es distinto del canal guardado:

1. Conservar el canal viejo en RAM. El LED y el refresh de peers no escriben el canal nuevo en NVS todavía.
2. Suspender STA, igual que el burst de arranque: desconectar WiFi, saltar al canal viejo, enviar `CHANNEL_CHANGE` tres veces con el canal nuevo, saltar al canal nuevo, reconectar WiFi.
3. En el Slave, tratar `CHANNEL_CHANGE` en `ESPNowBridge`. Hop, peers, NVS, actualizar `masterChannel` / `channelSyncCompleted`, ping al Master.
4. El Master guarda el canal nuevo en NVS cuando vuelve a ver al Slave.
5. Si no hay respuesta, reintentar el aviso unas pocas veces.

El corte de WiFi/MQTT dura lo mismo que el burst de reconexión.

### 4.2 Rescate — si el aviso se pierde

1. El Slave, a los 90 s sin RX, ya vuelve al 11.
2. Tras un cambio de canal, si algún Slave de confianza sigue offline, el Master hace un burst al 11 con el canal STA actual.
3. Ese rescate vale para cualquier Slave de confianza. Hoy el rescate automático solo mira circulación.
4. El botón Atlas sigue siendo el mando manual del mismo burst.

El Slave sigue sin unirse al AP y sin recorrer 1–13. El 11 sigue siendo solo encuentro.

### 4.3 Orden de implementación, cuando se pida

1. Slave: recibir y obedecer `CHANNEL_CHANGE` en el bridge.
2. Master: no pisar el canal viejo en NVS; avisar con STA suspend; confirmar con ping.
3. Master: rescate automático al 11 tras el cambio de canal, para cualquier Slave de confianza.
4. Bancada, sección 6.

---

## 5. Encaje por caso

| Caso | Ahora | Después del arreglo de canal |
|------|--------|------------------------------|
| Encendido juntos | Burst 11 → credenciales → canal operativo | Igual. El arreglo no cambia este camino |
| Mucho tiempo encendidos | Ping/pong en canal operativo. Slave vuelve al 11 solo tras 90 s sin Master | Igual mientras el router no cambie de canal |
| Slave enciende tarde | Espera en el 11. Master fuera de los 30 s solo rescata circulación o botón Atlas | Igual para el late boot. El rescate amplio del cambio de canal también ayuda si el Slave ya está en el 11 |
| Botón Atlas | Repite el burst de arranque. WiFi vuelve en ~2–3 s. Si el Slave ya está en el canal operativo, el ACK de credenciales puede expirar y el enlace vuelve al regresar el Master | Igual. Sigue siendo el mando manual |
| Router cambia de canal | Master sigue al WiFi. Slave se queda en el canal viejo. El aviso no cierra el caso. Recuperación: 90 s → 11, y luego rescate de circulación o botón | Aviso en el canal viejo y hop en segundos. Si se pierde, 90 s → 11 y burst automático con el canal nuevo |

---

## 6. Bancada, cuando se implemente

1. Emparejar Master y Slave en el canal actual del router. Relé con ACK.
2. Cambiar el canal del router con el Slave encendido. El Slave debe seguir en segundos. Relé con ACK otra vez. Serial Master: aviso en el canal viejo y canal nuevo. Serial Slave: `CHANNEL_CHANGE` y hop.
3. Repetir con el Slave apagado durante el cambio. Al encenderlo debe entrar por el 11 y recibir el canal nuevo.
4. WiFi/MQTT del Master pueden cortarse el tiempo del STA suspend y deben volver solos.

Hasta implementar, la prueba de cambio de canal documenta el hueco: Slave mudo en el canal viejo, vuelta al 11 a los 90 s, y encuentro solo si el Master visita el 11.

---

## 7. Archivos

| Repo | Archivos |
|------|----------|
| Master | `src/EspNowChannelPolicy.cpp`, `src/ESPNowController.cpp`, `src/HydroSystemCore.cpp`, `src/MasterSlaveManager.cpp`, `src/HmiUartBridge.cpp`, `include/Config.h` |
| Slave | `src/main.cpp`, `src/ESPNowBridge.cpp`, `src/ESPNowController.cpp`, `include/Config.h` |
| HMI | `src/ui/screens/RelaysHubScreen.cpp`, `src/uart/MasterLink.cpp` |

---

## 8. Relacionado

- [`HANDOFF_PROVISIONING_CREDS_STABLE.md`](HANDOFF_PROVISIONING_CREDS_STABLE.md) — contrato congelado de provisioning
- [`HANDOFF_PROVISIONING_CICLO_11.md`](HANDOFF_PROVISIONING_CICLO_11.md) — ciclo STA suspend
- [`HANDOFF_CHANNEL_SWITCH_URGENCIA.md`](HANDOFF_CHANNEL_SWITCH_URGENCIA.md) — antecedente 24 ago 2026
