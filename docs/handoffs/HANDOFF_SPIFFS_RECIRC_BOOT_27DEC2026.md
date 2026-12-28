# Handoff — SPIFFS ignoró `fn_recirculacao_continua` en el boot

**Fecha:** 2026-12-27  
**Banco:** Master `ESP32_HIDRO_1A575C`, COM4  
**Firmware de referencia (antes del arreglo):** `e9a0d83` — *Provision MQTT before hydro init and reuse the SSL pool…*  
**Estado:** arreglo en código, **sin flash** hasta que se pida `marcha`. Punto de retorno: `e9a0d83`.

Si el arreglo sale mal: `git checkout e9a0d83 -- src/DecisionEngine.cpp` y reflash. No hace falta factory reset. SPIFFS `/rules.json` lo restaura el retained MQTT `rules/fn_recirculacao_continua` si el archivo se pierde.

---

## Qué pasó (boot 216)

Orden de ese firmware: cloud + `[MQTT-PROV]` → hydro → Decision Engine.

```text
[BOOT] heap=104680 maxAlloc=57332 antes de MQTT-PROV
[MQTT-PROV] ok
[PROC] loaded rule=RULE_1788575838760 … heap=66880
✅ Regra carregada: DRENO
[PROC] loaded rule=RULE_1789183943645 … heap=65172
✅ Regra carregada: partial fill
❌ [DE] parseRule: sem condition/conditions/script/actions
⚠️ Regra SPIFFS corrompida/ignorada id=fn_recirculacao_continua
📋 2 regras carregadas do arquivo (1 ignoradas)
✅ Regras salvas em: /rules.json (2)
🧹 SPIFFS /rules.json reescrito sem regras inválidas
✅ Decision Engine iniciado com 2 regras
```

Segundos después:

```text
[MQTT] rx topic=hidrowave/ESP32_HIDRO_1A575C/rules/fn_recirculacao_continua len=1018
✅ [DE] Regra adicionada fn_recirculacao_continua: Recirculação contínua has_script=0
```

En boots anteriores, con Decision Engine **antes** de cloud y heap ~113796 / 112084, el mismo SPIFFS cargaba:

```text
✅ Regra carregada: Recirculação contínua
📋 3 regras carregadas do arquivo
```

El archivo ya era plano (`id` / `condition` / `actions`). `saveRulesToFile()` siempre escribe así vía `ruleToJSON()`. Un reboot extra no distinguía formato.

MQTT retained recuperó la regla en RAM. Eso no corrige SPIFFS.

---

## Por qué existe cada pieza (reevaluación)

| Pieza | Por qué está | Qué no hay que romper |
|-------|----------------|------------------------|
| Cloud + provision **antes** de hydro | TLS necesita bloque contiguo alto (`maxAlloc` ~57 KB). Después de hydro runtime queda ~40 KB. | No volver a poner provision después de hydro. |
| Hydro **antes** del DE | `RelayCoordinator::begin` necesita `HydroControl`. El DE actúa relés por el coordinator. | No adelantar el DE antes de coordinator/hydro sin rehacer ese cableado. |
| `/rules.json` en SPIFFS | LittleFS sobre partición SPIFFS daba `Corrupted dir pair`. Ver `PROC_FS_DECISION_ENGINE.md`. | Seguir en SPIFFS. |
| Un documento JSON para **todo** el archivo al cargar | El loader lee el archivo entero y recorre `rules[]`. | El parse padre tiene que caber; si no cabe, ArduinoJson 6.21 devuelve `NoMemory` y **no** entrega un JSON a medias. |
| Recorte de `cap` si `cap + 1536 > maxAlloc` | Evitar que `DynamicJsonDocument(cap)` nazca vacío cuando el heap está partido (~40 KB). | Recortar de más puede hacer fallar un archivo que sí cabía. En el boot 216 el padre **sí** parseó (hubo 2 reglas + 1 skip), así que el recorte no explica solo el skip. |
| `nestedRuleJson(24576)` en **cada** parse | `rule_json` a veces llega como **string**. 4 KB truncaba Full recharge (2 while + MAC). | Hace falta solo si `rule_json` es string. SPIFFS plano no trae `rule_json`. Reservar 24 KB en cada regla aprieta el heap post-hydro. |
| Fallback: si `rule_json` string falla, seguir con el sobre | Comentario: no sustituir `rule_body` por null. | El sobre MQTT tiene `rule_id` / `rule_name` y **no** tiene `condition`/`actions`. El parse cae en `sem condition/conditions/script/actions`. Si el string falla, hay que abortar esa regla, no fingir que el sobre es la regla. |
| Fallback `TIME_WINDOW` si solo hay `actions` | Recirc a veces llega con `conditions:[]`. | Se queda. En el boot 216 **no** saltó, así que esa regla no tenía `actions` visibles. |
| Purge: si `skipped > 0`, reescribir SPIFFS | Limpiar `RULE_*` muertas sin actions. | Un parse fallido por heap/sobre **no** es regla muerta. Reescribir borra `fn_recirculacao_continua` hasta que MQTT la devuelva. |
| Save regla a regla (4/8/12 KB) | Un bloque de 32 KB falla con `maxAlloc` ~40 KB. `JSON_BUFFER_SIZE=65536` quedó de cuando 32 KB overflowaba con 2 procedures. | No volver a serializar las 3 reglas en un solo documento grande. |
| MQTT upsert 16 KB + check `overflowed()` | Full recharge no cabe en 8 KB. Si overflow, se preserva el script anterior. | El loader de SPIFFS debe ser igual de conservador: si no puede leer bien, no tocar flash. |
| `fn_*` no se inventan desde NVS al boot | Comentario en `initDecisionEngine`: llegan por MQTT rules upsert. | Por eso, si SPIFFS las pierde, el retained las restaura. El arreglo tiene que hacer que SPIFFS **no** las pierda. |

ArduinoJson del proyecto: **6.21.6**. Si el pool se llena al deserializar, `deserializeJson` devuelve `NoMemory`. Un padre OK + tercera regla sin campos implica: el objeto existía (`id` visible) y el **cuerpo** que miró el parser no tenía condition/actions. Encaja con sobre no abierto o con regla realmente incompleta; **no** con un padre truncado a medias.

---

## Código de retorno (`e9a0d83`)

`DecisionEngine::loadRulesFromFile`:

- `cap = nread + nread/2 + 1024`, recorte a `maxAlloc - 1536`
- no registra `nread` / `cap` / `overflowed`
- si parse falla: skip + `saveRulesToFile` sin esa regla

`DecisionEngine::parseRuleFromJSON`:

- siempre `DynamicJsonDocument nestedRuleJson(24576)`
- si `rule_json` string falla, deja `rule_body` en el sobre

`HydroSystemCore::begin`: cloud/provision → hydro → coordinator → `initDecisionEngine()`.

---

## Qué no hacer al volver

- Factory reset / wizard: borra hydro, WiFi y `/rules.json`.
- `uploadfs` / erase: no hace falta para este fallo.
- Reboot solo para “ver el formato plano”: el archivo que falló ya era plano.

---

## Arreglo (código, pendiente de flash)

Archivo: `src/DecisionEngine.cpp`. No se movió el orden de boot.

1. **Carga:** log `nread/cap/heap/maxAlloc`. Ya no recorta `cap`. Si el documento nace vacío, `NoMemory` u `overflowed`, no monta reglas y **no toca** SPIFFS. MQTT retained puede reponerlas.
2. **Parse:** `nestedRuleJson` solo si `rule_json` es string. Suelo 24 KB por Full recharge. Si el sobre no se abre, esa regla falla; no se parsea el sobre vacío.
3. **Purge:** eliminado. Un skip deja SPIFFS intacto y loguea `cond/actions/rule_json`.
4. **Save:** sigue regla a regla (4/8/12 KB).

### Serial esperado tras `marcha`

```text
[DE] rules.json nread=… cap=… heap=… maxAlloc=…
✅ Regra carregada: DRENO
✅ Regra carregada: partial fill
✅ Regra carregada: Recirculação contínua
📋 3 regras carregadas do arquivo
```

No debe aparecer `SPIFFS /rules.json reescrito sem regras inválidas`.

Si una regla falla, debe verse `SPIFFS intacto` y el retained MQTT puede añadirla **sin** haber borrado el archivo.
