# Handoff: migrar EC de tensión analógica a 100% Modbus

**Fecha del marco:** 2026-12-24  
**Consumidor:** el agente, en la sesión futura de migración a producción.  
**No redescubrir el mapa ni el cableado.** Este documento es la fuente de verdad del banco.

**Origen banco (probado):**  
`SENSORE NOVOS/ESP-SENSORS/ESP-SENSORS-main/`

**Destino producción:**  
`SENSORE NOVOS/ESP-SENSORS'MODUBUS-main/`  
El nombre de carpeta lleva apóstrofo: `ESP-SENSORS'MODUBUS-main`.

**Handoff anterior, ya obsoleto en pines y en EC:**  
[`HANDOFF_PH_MODBUS_SENSORES.md`](./HANDOFF_PH_MODBUS_SENSORES.md)  
Ese texto todavía dice DI=GPIO 23 y EC por GPIO 33. No usarlo como mapa actual.

---

## 1. Qué quedó cerrado en el banco

El prototipo ya lee **pH y EC por el mismo MAX485**, los dos por Modbus RTU.

Última lectura estable del banco, los dos conectados:

```text
[SCAN] addr=1 OK  reg0=263   reg1=100     → pH
[SCAN] addr=2 OK  reg0=14130 reg1=21027   → EC
err 00/00

pH  = 9.90     temp pH = 28.4 °C
EC  = 2102.7 µS/cm
cal = 1413.0 µS/cm
```

La solución de prueba del usuario era ~2180 µS/cm. El transmisor estabilizó cerca de **2100**. Eso es lectura del equipo, no un error de escala `/10`.

**Marco de desarrollo:** el bus compartido funciona. La migración futura es llevar este modelo a producción y retirar el EC por tensión.

---

## 2. Hardware confirmado

| Señal | GPIO / valor | Notas |
|-------|----------------|-------|
| RS485 RO → ESP RX | **34** | `PH_RS485_RX_PIN` |
| RS485 DI ← ESP TX | **26** | `PH_RS485_TX_PIN`. GPIO 23 es el valor viejo y **no** funciona en esta placa |
| DE + RE | **32** | unidos, LOW = escuchar |
| Baud | **9600 8N1** | |
| MAX485 VCC | **3,3 V** | no 5 V hacia el ESP32 |
| Bus | A/B en paralelo, GND común | pH y EC juntos |
| EC alimentación | **12–24 Vdc** | el transmisor EC no se alimenta del 3,3 V del ESP32 |

Módulo visto en banco: cajita blanca **EC / TDS Sensor**, sin pantalla, bornes verdes, salida **RS485 Modbus**. Dirección de fábrica **1**. No tiene menú. La dirección se cambia por Modbus.

Resistencia 120 Ω: **no** hizo falta en este banco, 9600, cables cortos. El fallo “anda uno solo y fallan los dos” era dirección repetida, no falta de terminación.

---

## 3. Mapas Modbus confirmados

Función de lectura: holding registers **0x03**. Leer **2** registros desde `0x0000`.

### pH — dirección 1

| Registro | Contenido | Escala |
|----------|-----------|--------|
| `0x0000` | temperatura | `/ 10` → °C |
| `0x0001` | pH | `/ 10` |

Ejemplo: `reg0=263 reg1=100` → 26,3 °C y pH 10,00.

La temperatura de agua del sistema sale del **pH**, no del EC.

### EC — dirección 2

| Registro | Contenido | Escala |
|----------|-----------|--------|
| `0x0000` | referencia de calibración | `/ 10` → µS/cm. En banco quedó **14130 = 1413,0** |
| `0x0001` | **EC medido ahora** | `/ 10` → µS/cm |
| `0x0002` | dirección del transmisor | escritura |

**No tratar `reg0` del EC como EC vivo.**  
**No tratar `reg1` del EC como temperatura.**

Prueba que cerró el mapa:

- En solución ~2180, `reg0` se quedó en `14130`.
- `reg1` subió de ~160 a ~21000.
- `reg1 / 10` ≈ 2100 µS/cm.

Si el firmware muestra `EC=1413` y `ec_C=2100`, está leyendo el mapa al revés.

Manual genérico de este tipo de módulo: `reg0` = calibration fluid EC, `reg1` = current EC/TDS, `reg2` = address. Coincide con el banco.

Sonda al aire, banco 2026-12-24:

```text
reg0=14130  cal=1413.0
reg1=142    EC=14.2 µS/cm
pH=9.90     temp=28.6 °C
err 00/00
```

En aire el EC baja a ~14–16 µS/cm. Eso es lectura válida, no fallo de bus. El ideal en aire sería cerca de 0; el resto es offset/humedad de la celda.

---

## 3.1 Contrato para el master

El master de producción procesa **valores ya convertidos**. No guarda el raw como si fuera la magnitud final.

```text
pH_addr = 1
temp_C  = ph.reg0 / 10
pH      = ph.reg1 / 10

EC_addr = 2
ec_cal  = ec.reg0 / 10     # referencia, no entra al lazo
ec_raw  = ec.reg1          # entero Modbus
EC_uS   = ec.reg1 / 10     # único EC de control
```

| Campo master | Fuente | Unidad | Uso |
|--------------|--------|--------|-----|
| `temperature` | pH `reg0 / 10` | °C | temp de agua, telemetría |
| `pH` | pH `reg1 / 10` | pH | control pH |
| `ec` | EC `reg1 / 10` | µS/cm | auto EC, dilución, MQTT, HMI |
| `ec_raw` | EC `reg1` | entero | log / diagnóstico |
| `ec_cal` | EC `reg0 / 10` | µS/cm | log / diagnóstico |
| `ec_cal_raw` | EC `reg0` | entero | log / diagnóstico |

Reglas de proceso:

1. Leer cada esclavo con función `0x03`, start `0x0000`, count `2`.
2. Convertir siempre `/ 10` antes de control o telemetría.
3. El lazo usa solo `EC_uS`. `ec_cal` no corrige ni sustituye al EC vivo.
4. `err=0x00` = lectura Modbus válida, aunque la sonda esté al aire y EC ≈ 15.
5. Sonda al aire no es timeout ni CRC. No invalidar el bus por EC bajo.
6. Temperatura de agua = pH. El EC de este módulo no entrega temperatura en `reg0`/`reg1`.
7. No reaplicar la curva analógica de temperatura sobre este EC, salvo prueba nueva.
8. `EC STATUS` de producción debe mostrar: addr, `ec_cal`, `ec_raw`, `EC_uS`, error.

Ejemplo de tabla del prototipo, ya en el formato que el master debe entender:

```text
| EC     | ec_raw | ec_cal | pH   | ph_C | err   |
| 2102.7 |  21027 | 1413.0 | 9.90 | 28.4 | 00/00 |  ← sonda en solución
|   14.2 |    142 | 1413.0 | 9.90 | 28.6 | 00/00 |  ← sonda al aire
```

---

## 4. Direcciones: regla dura

Dos esclavos **no** pueden compartir la dirección 1.

Síntomas ya vistos:

| Situación | Log |
|-----------|-----|
| Solo pH en addr 1 | pH OK |
| Solo EC en addr 1 | addr 1 devuelve mapa EC; firmware viejo lo interpretaba como pH |
| Los dos en addr 1 | `0xE0` / `0xE3` en addr 1; addr 2 `0xE2` |
| EC ya en addr 2 y pH en addr 1 | los dos OK, `err 00/00` |

Cambio de dirección hecho en banco, **solo con el EC conectado**:

1. Leer addr 1, `0x0000` x2. Debe verse `reg0=14130`.
2. `0x07D0` de este módulo respondió error `0x02` (no es el mapa SN-3002).
3. `0x0002` devolvió `1`.
4. Escribir `2` en `0x0002`. El firmware de banco prueba función `0x10` y, si falla, `0x06`.
5. Aunque la escritura devolvió `0xE0` / `0xE2`, el equipo **ya respondía en addr 2**. Verificar leyendo addr 2, no solo el código de la escritura.
6. Después del cambio: `addr=1` pH, `addr=2` EC.

En producción **no** dejar `EC_SET_ADDR_AT_BOOT` escribiendo en cada arranque con los dos sensores en el bus. El cambio de dirección es de puesta en marcha, con un solo esclavo.

El heurístico del prototipo `looksLikeEcOnAddr1()` quedó viejo: exige `reg1 <= 800`. Con la sonda en ~2100 µS/cm, `reg1` vale ~21000 y ese filtro rechazaría un EC que sí está en addr 1. Si se porta el cambio de dirección, identificar el EC por `reg0` de calibración (~14130) o por lectura de `0x0002`, no por `reg1` bajo.

---

## 5. Estado actual de producción

Producción **ya no instancia** `EcAnalogSensor` en `HydroControl` cuando `USE_PH_MODBUS_SENSOR=1`. Eso se adelantó en esta misma línea de trabajo, y **compiló**. **No está validado en la placa de producción** con este transmisor EC.

Hecho en código de producción:

- `Rs485Bus` compartido, pines 34 / 26 / 32, 9600.
- `PhModbusSensor` en addr 1.
- `EcModbusSensor` en addr 2.
- Mapa EC: `EC_MODBUS_CAL_REG=0x0000`, `EC_MODBUS_REG=0x0001`, escala 10.
- `readEC()` lee 2 registros y usa `reg1 / 10`.
- Calibración Modbus: los métodos `calibrate*` solo avisan que se calibra en el transmisor.
- `HIDRO_EC_REQUIRES_PH_MODBUS=0`.
- Temp de agua = Modbus pH.

Todavía legado, no usar como camino de lectura:

- `src/EcAnalogSensor.cpp` sigue en el árbol.
- `TDS_PIN` / `EC_SENSOR_ANALOG_PIN` = GPIO 33.
- `EC_SENSOR_RANGE_US_CM`, `TDS_VREF`, factor K NVS `ec_sensor/cal_k`.
- Comandos seriales `EC CAL 1413` y `EC K`.
- Comentarios de `Config.h` y [`GPIO_PIN_MAP_CORE.md`](../GPIO_PIN_MAP_CORE.md) todavía dicen EC analógico en GPIO 33 y RS485 DI en GPIO 23.

`Rs485Bus` de producción **no** tiene escritura ni scan. El prototipo sí: `writeSingleRegister`, `writeHoldingRegister`, `scanHoldingRegisters`.

Límites:

| Define | Prototipo | Producción |
|--------|-----------|------------|
| `MAX_EC` | 20000 | **10000** |
| Rango módulo banco | 0–4400 µS/cm típico de esta familia | igual |

Una lectura ~2100 entra en `MAX_EC` 10000. No subir el rango a ciegas.

Ventana EC de producción: `EC_BATCH_PERIOD_MS` = 200 ms × 30 = **6 s**. El prototipo lee cada 5 s. No hace falta copiar el intervalo del banco.

---

## 6. Qué hacer en la migración futura

Orden obligatorio. No saltar al firmware de producción sin repetir el banco si el hardware cambió.

### A. Banco, antes de tocar producción

1. Confirmar pH addr 1 y EC addr 2, los dos en el mismo A/B.
2. Scan: `addr=1` mapa pH, `addr=2` `reg0≈14130`, `reg1` = EC vivo ×10.
3. Cambiar la solución y ver que **solo `reg1` del EC** se mueve.
4. `err` debe quedar `00/00` varios minutos.

### B. Producción: cerrar el modelo 100% Modbus

1. Tratar `ESP-SENSORS'MODUBUS-main` como destino. No mezclar el `platformio.ini` del prototipo.
2. Dejar una sola lectura de EC: `EcModbusSensor::readEC()` → `reg1 / 10`. Ver contrato §3.1.
3. Publicar también la referencia `reg0 / 10` en log/`EC STATUS`, sin usarla como EC de control.
4. Temperatura de agua y compensación: seguir con pH `reg0 / 10`. `EcModbusSensor::lastTempC()` hoy queda `NAN` a propósito.
5. Sacar del camino de control el ADC GPIO 33, el factor K y `EC_SENSOR_RANGE_US_CM`.
6. Dejar `EcAnalogSensor` fuera del build o detrás de un flag apagado. No borrar a ciegas si otro env todavía lo usa: revisar `platformio.ini` y `USE_PH_MODBUS_SENSOR`.
7. Actualizar comandos:
   - `EC CAL 1413` no debe fingir calibración analógica.
   - `EC STATUS` debe mostrar addr, `reg0` cal, `reg1` raw, EC, error.
8. Portar escritura Modbus a `Rs485Bus` de producción **solo** si hace falta reasignar dirección. Hacerlo como herramienta de servicio, no en cada boot.
9. Actualizar `GPIO_PIN_MAP_CORE.md` y el handoff viejo de pH: DI=**26**, EC por RS485 addr 2, GPIO 33 libre de ADC EC.
10. GPIO 32 sigue siendo DE/RE. No devolver niveles de tanque a ese pin.

### C. Control e integración

Revisar, sin cambiar la lógica de dosificación hasta ver EC Modbus estable en la placa de producción:

- `HydroControl` ventana EC / `consumeWindowReady()`
- auto EC, dilución, reglas, MQTT, HMI, `EC STATUS`
- `isValidEcMicroSiemens()`
- acople `HIDRO_EC_REQUIRES_PH_MODBUS` (hoy 0: EC puede valer aunque pH falle)

El EC Modbus ya viene compensado por el transmisor. No reaplicar la curva analógica de temperatura encima, salvo que una prueba demuestre lo contrario.

### D. Validación en placa de producción

No dar por migrado solo porque compile.

1. Subir firmware de producción **solo si el usuario lo pide**.
2. Mismos pines 34/26/32, EC en 12–24 V, A/B/GND.
3. Log de arranque: pH addr 1, EC addr 2.
4. `EC STATUS` y telemetría: EC ≈ solución patrón, no 1413 fijo.
5. Cortar A del EC: pH sigue; EC inválido. Reconectar: los dos vuelven.
6. Ciclo de control que use EC, al menos una lectura estable de varios minutos.
7. Confirmar que GPIO 33 ya no participa en la medición.

---

## 7. Archivos a mirar

Prototipo, referencia de lectura ya probada:

- `ESP-SENSORS-main/include/Config.h`
- `ESP-SENSORS-main/src/Rs485Bus.cpp`
- `ESP-SENSORS-main/src/PhModbusSensor.cpp`
- `ESP-SENSORS-main/src/EcModbusSensor.cpp`
- `ESP-SENSORS-main/src/main.cpp`

Producción, destino:

- `ESP-SENSORS'MODUBUS-main/include/Config.h`
- `ESP-SENSORS'MODUBUS-main/include/Rs485Bus.h`
- `ESP-SENSORS'MODUBUS-main/src/Rs485Bus.cpp`
- `ESP-SENSORS'MODUBUS-main/src/PhModbusSensor.cpp`
- `ESP-SENSORS'MODUBUS-main/src/EcModbusSensor.cpp`
- `ESP-SENSORS'MODUBUS-main/src/HydroControl.cpp`
- `ESP-SENSORS'MODUBUS-main/src/EcAnalogSensor.cpp` (legado)
- `ESP-SENSORS'MODUBUS-main/platformio.ini`

Compilar:

```text
python -m platformio run
```

`pio` no está en el PATH. En producción el `build_dir` es `C:/pio-build/esp-hidrowave-master`.

Monitor / upload: **COM4**, 115200. Si el monitor está abierto, el upload falla. No flashear si el usuario no lo pidió.

---

## 8. Errores ModbusMaster

| Código | Significado útil en este banco |
|--------|--------------------------------|
| `0x00` | OK |
| `0xE0` | ID de esclavo inválido; también aparece en choque de dos equipos en la misma addr |
| `0xE1` | función inválida |
| `0xE2` | timeout, nadie contestó |
| `0xE3` | CRC; típico de choque o cable A/B flojo |
| `0x02` | dirección de registro ilegal |

---

## 9. Qué no hacer

- No volver a GPIO 23 para DI.
- No leer EC analógico por GPIO 33 en el modelo nuevo.
- No poner pH y EC los dos en dirección 1.
- No interpretar el EC con el mapa del pH.
- No usar `reg0` del EC como valor de control.
- No asumir que `reg1` del EC es temperatura.
- No escribir dirección con pH y EC juntos en el bus.
- No copiar el firmware mínimo del prototipo encima de producción.
- No tratar este handoff como si producción ya estuviera validada en campo.

---

## 10. Criterio de migración terminada

La migración a producción está cerrada solo cuando, en la placa de producción:

1. pH addr 1 y EC addr 2 leen juntos en el mismo MAX485.
2. El valor de control de EC sale de `reg1 / 10` y sigue a la solución.
3. `reg0 / 10` se muestra como calibración, no como EC vivo.
3b. El master consume el contrato §3.1: control = `EC_uS`; aire ≈ 15 µS/cm sigue siendo lectura válida.
4. GPIO 33 no se usa para medir EC.
5. Auto EC / dilución / telemetría usan ese EC Modbus.
6. Quedó log de varios minutos con `err` OK y sin `0xE0`/`0xE2`/`0xE3`.
