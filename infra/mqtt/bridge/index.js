/**
 * HIDROWAVE Bridge â€” telemetria + heartbeat + presenÃ§a + Auto EC UX
 * Subscribe:
 *   hidrowave/+/telemetry     → INSERT hydro_measurements + environment_data
 *   hidrowave/+/levels          → PATCH device_status level_* (on-change, sin throttle 30s)
 *   hidrowave/+/heartbeat       → PATCH device_status
 *   hidrowave/+/status          → PATCH device_status.is_online (LWT)
 *   hidrowave/+/ec_operation    → PATCH relay_master.ec_operation_*
 *   hidrowave/+/dose            → INSERT nutrient_dosages
 *   hidrowave/+/ph_operation    → PATCH relay_master.ph_operation_*
 *   hidrowave/+/ph_dose         → INSERT ph_dosages
 *   hidrowave/+/ec_metric       → INSERT ec_controller_metrics
 *   hidrowave/+/ph_metric       → INSERT ph_controller_metrics
 *   hidrowave/+/ec_gain         → PATCH ec_config_view.k_value (K aprendido firmware)
 *   hidrowave/+/ec_nutrients    → PATCH ec_config_view.nutrients (receta HMI)
 *   hidrowave/+/ph_gain         → PATCH ph_config_view k_acid/k_base
 *   hidrowave/+/auto_switch     → PATCH auto_enabled en ec_config_view / ph_config_view
 *   hidrowave/+/hmi_loop        → PATCH Auto EC/pH (agresividad, consumo 24 h, banda, volumen)
 *   hidrowave/+/ph_flow         → PATCH ph_config_view caudales y relés pH
 *   hidrowave/+/ph_ml           → PATCH ml_per_ph_unit_acid / ml_per_ph_unit_base
 *   hidrowave/+/command_ack     → RPC complete_relay_command
 *   hidrowave/+/rule_executed   → INSERT relay_commands (DE local espejo)
 *   hidrowave/+/procedure_finished → INSERT procedure_events (Complete/Aborted)
 *   hidrowave/+/relay/state     → PATCH relay_master / relay_slaves
 *
 * Publish (downlink):
 *   hidrowave/{id}/pump_quantity  → snapshot retained total_ml (paridad HMI Quantity ↔ web)
 */
import 'dotenv/config';
import mqtt from 'mqtt';
import ws from 'ws';
import { createHash } from 'crypto';
import { readFileSync, writeFileSync } from 'fs';
import { dirname, join } from 'path';
import { fileURLToPath } from 'url';
import { createClient } from '@supabase/supabase-js';
import { evaluateSchedules } from './schedule-evaluator.js';
import { publishMqttJson, publishRuleUpsertMqtt } from './schedule-mqtt-publish.js';

const OWNER_EMAILS_PATH = join(dirname(fileURLToPath(import.meta.url)), 'device-owner-emails.json');
const ownerReleaseInFlight = new Set();
const catalogDevices = new Set();
const catalogPublished = new Map();

const DEVICE_ID_RE = /^ESP32_HIDRO_[0-9A-F]{6}$/;
const SLAVE_MAC_RE = /^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$/;

const TOPICS = [
  'hidrowave/+/telemetry',
  'hidrowave/+/levels',
  'hidrowave/+/heartbeat',
  'hidrowave/+/status',
  'hidrowave/+/ec_operation',
  'hidrowave/+/dose',
  'hidrowave/+/ph_operation',
  'hidrowave/+/ph_dose',
  'hidrowave/+/ec_metric',
  'hidrowave/+/ph_metric',
  'hidrowave/+/ec_gain',
  'hidrowave/+/ec_nutrients',
  'hidrowave/+/ph_gain',
  'hidrowave/+/auto_switch',
  'hidrowave/+/hmi_loop',
  'hidrowave/+/ph_flow',
  'hidrowave/+/ph_ml',
  'hidrowave/+/ec_dilution',
  'hidrowave/+/command_ack',
  'hidrowave/+/rule_executed',
  'hidrowave/+/procedure_finished',
  'hidrowave/+/relay/state',
  'hidrowave/+/hmi_rule_set',
  'hidrowave/+/circ/config',
];

const EC_OPERATION_STATES = new Set([
  'idle',
  'dosing',
  'waiting_nutrient',
  'recirculating',
  'ec_check_pending',
  'diluting_draining',
  'diluting_filling',
]);

const EC_DILUTION_SOURCES = new Set(['auto', 'manual', 'web']);

const DOSE_SOURCES = new Set(['auto_ec', 'manual', 'web']);
const WATER_LEVEL_VALUES = new Set([
  'vazio',
  'baixo',
  'medio',
  'medio_alto',
  'alto',
  'medio_baixo', // aceptado → normaliza a medio
]);
const INTERLOCK_MODE_VALUES = new Set(['normal', 'carrera', 'indep']);

/** Canonical: 2/4=medio, 3/4=medio_alto. medio_baixo → medio. */
function normalizeWaterLevel(raw) {
  if (raw == null) return null;
  const s = String(raw);
  if (s === 'medio_baixo') return 'medio';
  if (WATER_LEVEL_VALUES.has(s) && s !== 'medio_baixo') return s;
  return null;
}

function normalizeInterlockMode(raw) {
  if (raw == null) return null;
  const s = String(raw).toLowerCase();
  return INTERLOCK_MODE_VALUES.has(s) ? s : null;
}

const PH_OPERATION_STATES = new Set([
  'idle',
  'dosing',
  'recirculating',
  'ph_check_pending',
]);

const PH_DOSE_SOURCES = new Set(['auto_ph', 'manual', 'web']);
const PH_DOSE_DIRECTIONS = new Set(['up', 'down']);

const telemetryThrottleMs = parseInt(process.env.TELEMETRY_THROTTLE_MS || '30000', 10);
const levelsEventThrottleMs = parseInt(process.env.LEVELS_EVENT_THROTTLE_MS || '300', 10);
const heartbeatThrottleMs = parseInt(process.env.HEARTBEAT_THROTTLE_MS || '55000', 10);
const heartbeatStaleMs = parseInt(process.env.HEARTBEAT_STALE_MS || '120000', 10);
const ecOperationThrottleMs = parseInt(process.env.EC_OPERATION_THROTTLE_MS || '2000', 10);
const phOperationThrottleMs = parseInt(process.env.PH_OPERATION_THROTTLE_MS || '2000', 10);
const relayStateThrottleMs = parseInt(process.env.RELAY_STATE_THROTTLE_MS || '1000', 10);
const relayStateCoalesceMs = parseInt(process.env.RELAY_STATE_COALESCE_MS || '300', 10);
const relayHeartbeatThrottleMs = parseInt(process.env.RELAY_HEARTBEAT_THROTTLE_MS || '45000', 10);

const COMMAND_ACK_STATUSES = new Set(['completed', 'failed']);
const RULE_EXECUTED_ACTIONS = new Set(['on', 'off', 'toggle']);
const RULE_EXECUTED_DEDUP_MS = parseInt(process.env.RULE_EXECUTED_DEDUP_MS || '60000', 10);
const PROCEDURE_FINISHED_STATUSES = new Set(['completed', 'aborted']);
const PROCEDURE_FINISHED_DEDUP_MS = parseInt(
  process.env.PROCEDURE_FINISHED_DEDUP_MS || '60000',
  10
);
/** No auto-desactivar FNs (p.ej. fn_recirculacao_continua). */
const PROCEDURE_AUTO_DISABLE = process.env.PROCEDURE_AUTO_DISABLE !== '0';
const PROCEDURE_AUTO_DISABLE_SKIP_PREFIX = 'fn_';
const BRIDGE_AUTO_DISABLE_BY = 'bridge:procedure_finished';

// Alinhado com CHECK Supabase: environment_data_temperature_check / environment_data_humidity_check
const ENV_TEMP_MIN = 0;
const ENV_TEMP_MAX = 50;
const ENV_HUMIDITY_MIN = 0;
const ENV_HUMIDITY_MAX = 100;

const RETAIN_SUBSCRIBE_GRACE_MS = parseInt(process.env.RETAIN_SUBSCRIBE_GRACE_MS || '3000', 10);
let subscribedAt = 0;

const lastTelemetryInsertByDevice = new Map();
const lastLevelsEventByDevice = new Map();
/** Último fingerprint L1–L4+wl aplicado — no throttle si el estado cambió. */
const lastLevelsPayloadByDevice = new Map();
const lastHeartbeatUpsertByDevice = new Map();
const lastHeartbeatAtByDevice = new Map();
const lastEcOperationSnapshotByDevice = new Map();
const lastPhOperationSnapshotByDevice = new Map();
const lastRelayStatePatchByDevice = new Map();
const lastRelayHeartbeatPatchByDevice = new Map();
const pendingRelayStatePatches = new Map();
const completedCommandAckIds = new Map();
const ruleExecutedEventIds = new Map();
const procedureFinishedEventIds = new Map();

function requireEnv(name) {
  const v = process.env[name];
  if (!v) {
    console.error(`[bridge] Missing env: ${name}`);
    process.exit(1);
  }
  return v;
}

const supabase = createClient(
  requireEnv('SUPABASE_URL'),
  requireEnv('SUPABASE_SERVICE_ROLE_KEY'),
  {
    auth: { persistSession: false, autoRefreshToken: false },
    realtime: { transport: ws },
  }
);

const mqttHost = process.env.MQTT_HOST || '127.0.0.1';
const mqttPort = process.env.MQTT_PORT || '1883';
const mqttUrl = `mqtt://${mqttHost}:${mqttPort}`;

function parseDeviceIdFromTopic(topic, expectedSuffix) {
  const parts = topic.split('/');
  if (parts.length !== 3 || parts[0] !== 'hidrowave' || parts[2] !== expectedSuffix) {
    return null;
  }
  return parts[1];
}

function topicSuffix(topic) {
  const parts = topic.split('/');
  return parts.length === 3 ? parts[2] : null;
}

function isValidDeviceId(deviceId) {
  return DEVICE_ID_RE.test(deviceId);
}

function checkDeviceIdMatch(deviceId, payload) {
  if (payload.device_id && payload.device_id !== deviceId) {
    return { ok: false, reason: 'device_id mismatch topic vs json' };
  }
  return { ok: true };
}

function validateEnvironmentFields(airTemp, humidity) {
  if (Number.isNaN(airTemp) || Number.isNaN(humidity)) {
    return {
      ok: false,
      reason: 'air_temp/humidity missing or not a number',
    };
  }
  if (airTemp < ENV_TEMP_MIN || airTemp > ENV_TEMP_MAX) {
    return {
      ok: false,
      reason: `temperature ${airTemp} outside [${ENV_TEMP_MIN}, ${ENV_TEMP_MAX}] (environment_data_temperature_check)`,
      field: 'temperature',
      value: airTemp,
      min: ENV_TEMP_MIN,
      max: ENV_TEMP_MAX,
    };
  }
  if (humidity < ENV_HUMIDITY_MIN || humidity > ENV_HUMIDITY_MAX) {
    return {
      ok: false,
      reason: `humidity ${humidity} outside [${ENV_HUMIDITY_MIN}, ${ENV_HUMIDITY_MAX}] (environment_data_humidity_check)`,
      field: 'humidity',
      value: humidity,
      min: ENV_HUMIDITY_MIN,
      max: ENV_HUMIDITY_MAX,
    };
  }
  return {
    ok: true,
    row: {
      temperature: airTemp,
      humidity,
    },
  };
}

function logEnvironmentValues(deviceId, airTemp, humidity) {
  const tempStr = Number.isNaN(airTemp) ? 'n/a' : airTemp;
  const humStr = Number.isNaN(humidity) ? 'n/a' : humidity;
  console.log(
    `[bridge] environment_data ${deviceId} temp=${tempStr} hum=${humStr} ` +
      `(restricÃµes temp ${ENV_TEMP_MIN}-${ENV_TEMP_MAX}, hum ${ENV_HUMIDITY_MIN}-${ENV_HUMIDITY_MAX})`
  );
}

/** ph_controller_metrics.ph_before es numeric(8,3) â€” clamp PV RS485 basura en banco */
function clampPhMetricColumn(ph) {
  if (!Number.isFinite(ph)) return 0;
  const MAG = 99.999;
  if (ph > MAG) return MAG;
  if (ph < -MAG) return -MAG;
  return Math.round(ph * 1000) / 1000;
}

function sanitizeErrorH(phBefore, phSetpoint, errorH) {
  let h = Number(errorH ?? 0);
  if (!Number.isFinite(h)) {
    h = (clampPhMetricColumn(phBefore) - clampPhMetricColumn(phSetpoint)) * 1e-6;
  }
  if (!Number.isFinite(h)) return 0;
  const MAX = 1e6;
  if (h > MAX) return MAX;
  if (h < -MAX) return -MAX;
  return h;
}

/** pH clamp 0â€“14 para grÃ¡ficos (ph_display_clamped); ph_raw guarda PV MQTT crudo. */
function clampPhDisplay(ph) {
  if (!Number.isFinite(ph)) return null;
  if (ph < 0) return 0;
  if (ph > 14) return 14;
  return Math.round(ph * 1000) / 1000;
}

function resolveEcUsCmFromPayload({ ec, tds }) {
  if (Number.isFinite(ec)) {
    return Math.round(ec * 100) / 100;
  }
  if (Number.isFinite(tds)) {
    return Math.round(tds * 100) / 100;
  }
  return null;
}

function applyHydroRawColumns(hydroRow, { ph, temperature, tds, ec }) {
  if (Number.isFinite(ph)) {
    hydroRow.ph_raw = ph;
    const clamped = clampPhDisplay(ph);
    if (clamped != null) {
      hydroRow.ph_display_clamped = clamped;
      hydroRow.ph = clamped;
    }
  }
  if (Number.isFinite(temperature)) {
    hydroRow.temperature_raw = temperature;
    hydroRow.temperature = temperature;
  }
  const ecUsCm = resolveEcUsCmFromPayload({ ec, tds });
  if (ecUsCm != null) {
    hydroRow.ec = ecUsCm;
  }
}

/** Limita a columnas numeric(p,s) de Supabase (evita overflow en banco dev) */
function clampDbNumeric(value, maxAbs, decimals = 3) {
  if (!Number.isFinite(value)) return 0;
  let n = value;
  if (n > maxAbs) n = maxAbs;
  if (n < -maxAbs) n = -maxAbs;
  const factor = 10 ** decimals;
  return Math.round(n * factor) / factor;
}

function validateTelemetry(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const waterLevelOk = payload.water_level_ok;
  if (typeof waterLevelOk !== 'boolean') {
    return { ok: false, reason: 'water_level_ok must be boolean' };
  }

  const hasTemp = payload.temperature != null;
  const hasPh = payload.ph != null;
  const temperature = hasTemp ? Number(payload.temperature) : null;
  const ph = hasPh ? Number(payload.ph) : null;

  const legacyTdsRaw = payload.tds != null ? Number(payload.tds) : null;
  const ecPayload = payload.ec != null ? Number(payload.ec) : null;

  if (hasTemp && !Number.isFinite(temperature)) {
    return { ok: false, reason: 'temperature must be a finite number when present' };
  }
  if (hasPh && !Number.isFinite(ph)) {
    return { ok: false, reason: 'ph must be a finite number when present' };
  }
  if (payload.ec != null && !Number.isFinite(ecPayload)) {
    return { ok: false, reason: 'ec must be a finite number when present' };
  }
  if (payload.tds != null && !Number.isFinite(legacyTdsRaw)) {
    return { ok: false, reason: 'tds must be a finite number when present (legacy alias for ec µS/cm)' };
  }

  const resolvedEc = resolveEcUsCmFromPayload({
    ec: payload.ec != null ? ecPayload : null,
    tds: payload.tds != null ? legacyTdsRaw : null,
  });
  const hasEc = resolvedEc != null;

  const hydroRow = {
    device_id: deviceId,
    water_level_ok: waterLevelOk,
    ...(typeof payload.level_1 === 'boolean' ? { level_1: payload.level_1 } : {}),
    ...(typeof payload.level_2 === 'boolean' ? { level_2: payload.level_2 } : {}),
    ...(typeof payload.level_3 === 'boolean' ? { level_3: payload.level_3 } : {}),
    ...(typeof payload.level_4 === 'boolean' ? { level_4: payload.level_4 } : {}),
    ...(normalizeWaterLevel(payload.water_level)
      ? { water_level: normalizeWaterLevel(payload.water_level) }
      : {}),
    ...(typeof payload.levels_simulated === 'boolean'
      ? { levels_simulated: payload.levels_simulated }
      : {}),
  };

  applyHydroRawColumns(hydroRow, {
    ph: hasPh ? ph : null,
    temperature: hasTemp ? temperature : null,
    tds: payload.tds != null ? legacyTdsRaw : null,
    ec: payload.ec != null ? ecPayload : null,
  });

  const airTempRaw =
    payload.air_temp != null ? Number(payload.air_temp) : hasTemp ? temperature : NaN;
  const humidityRaw = payload.humidity != null ? Number(payload.humidity) : NaN;

  let envRow = null;
  let envSkip = null;
  const envCheck = validateEnvironmentFields(airTempRaw, humidityRaw);
  if (envCheck.ok) {
    envRow = {
      device_id: deviceId,
      temperature: envCheck.row.temperature,
      humidity: envCheck.row.humidity,
    };
  } else if (payload.air_temp != null || payload.humidity != null) {
    envSkip = envCheck;
  }

  return {
    ok: true,
    hydroRow,
    sensorFields: { hasPh, hasTemp, hasEc },
    deviceStatusPatch: buildLevelDeviceStatusPatch(payload),
    envRow,
    envSkip,
    envReceived:
      payload.air_temp != null || payload.humidity != null
        ? { airTemp: airTempRaw, humidity: humidityRaw }
        : null,
  };
}

function buildLevelDeviceStatusPatch(payload) {
  const patch = {};
  if (typeof payload.level_1 === 'boolean') patch.level_1 = payload.level_1;
  if (typeof payload.level_2 === 'boolean') patch.level_2 = payload.level_2;
  if (typeof payload.level_3 === 'boolean') patch.level_3 = payload.level_3;
  if (typeof payload.level_4 === 'boolean') patch.level_4 = payload.level_4;
  const wl = normalizeWaterLevel(payload.water_level);
  if (wl) patch.water_level = wl;
  if (typeof payload.water_level_ok === 'boolean') {
    patch.water_level_ok = payload.water_level_ok;
  }
  if (typeof payload.levels_simulated === 'boolean') {
    patch.levels_simulated = payload.levels_simulated;
  }
  if (typeof payload.circulation_typed === 'boolean') {
    patch.circulation_typed = payload.circulation_typed;
  }
  if (typeof payload.circulation_mix_ok === 'boolean') {
    patch.circulation_mix_ok = payload.circulation_mix_ok;
  }
  const im = normalizeInterlockMode(payload.interlock_mode);
  if (im) patch.level_interlock_mode = im;
  return Object.keys(patch).length > 0 ? patch : null;
}

async function patchDeviceLevel(deviceId, patch) {
  if (!patch || Object.keys(patch).length === 0) return true;

  const nowIso = new Date().toISOString();
  const { error } = await supabase
    .from('device_status')
    .update({ ...patch, last_seen: nowIso, updated_at: nowIso })
    .eq('device_id', deviceId);

  if (error) {
    console.error(`[bridge] device_status level patch failed (${deviceId}):`, error.message);
    return false;
  }
  console.log(
    `[bridge] PATCH device_status ${deviceId} water_level=${patch.water_level ?? '-'}`
  );
  return true;
}

function validateHeartbeat(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const wifiRssi = Number(payload.wifi_rssi);
  const freeHeap = Number(payload.free_heap);
  const uptimeSeconds = Number(payload.uptime_seconds);
  const rebootCount = Number(payload.reboot_count);

  if (!Number.isInteger(wifiRssi)) {
    return { ok: false, reason: 'wifi_rssi must be integer' };
  }
  if (!Number.isFinite(freeHeap) || freeHeap < 0) {
    return { ok: false, reason: 'free_heap must be non-negative number' };
  }
  if (!Number.isFinite(uptimeSeconds) || uptimeSeconds < 0) {
    return { ok: false, reason: 'uptime_seconds must be non-negative number' };
  }
  if (!Number.isInteger(rebootCount) || rebootCount < 0) {
    return { ok: false, reason: 'reboot_count must be non-negative integer' };
  }

  const firmwareVersion =
    payload.firmware_version != null ? String(payload.firmware_version) : null;
  const ipAddress =
    payload.ip_address != null && String(payload.ip_address).length > 0
      ? String(payload.ip_address)
      : null;

  return {
    ok: true,
    row: {
      device_id: deviceId,
      wifi_rssi: wifiRssi,
      free_heap: Math.floor(freeHeap),
      uptime_seconds: Math.floor(uptimeSeconds),
      reboot_count: rebootCount,
      firmware_version: firmwareVersion,
      ip_address: ipAddress,
    },
  };
}

function validateEcOperation(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const state = String(payload.ec_operation_state || '');
  if (!EC_OPERATION_STATES.has(state)) {
    return { ok: false, reason: `invalid ec_operation_state: ${state}` };
  }

  const remaining = Number(payload.ec_operation_remaining_sec);
  const nextCheck = Number(payload.ec_next_check_in_sec);
  const cycleRaw = payload.ec_operation_cycle_remaining_sec;
  let cycleRemaining =
    cycleRaw == null || cycleRaw === '' ? 0 : Number(cycleRaw);
  if (!Number.isFinite(remaining) || remaining < 0) {
    return { ok: false, reason: 'ec_operation_remaining_sec must be >= 0' };
  }
  if (!Number.isFinite(nextCheck) || nextCheck < 0) {
    return { ok: false, reason: 'ec_next_check_in_sec must be >= 0' };
  }
  if (!Number.isFinite(cycleRemaining) || cycleRemaining < 0) {
    return { ok: false, reason: 'ec_operation_cycle_remaining_sec must be >= 0' };
  }
  // Solo dose/recirc llevan ETA de ciclo; idle/check_pending/dilution → 0 (anti-huérfano).
  if (
    state === 'idle' ||
    state === 'ec_check_pending' ||
    state === 'diluting_draining' ||
    state === 'diluting_filling'
  ) {
    cycleRemaining = 0;
  }

  return {
    ok: true,
    row: {
      device_id: deviceId,
      ec_operation_state: state,
      ec_operation_remaining_sec: Math.floor(remaining),
      ec_operation_cycle_remaining_sec: Math.floor(cycleRemaining),
      ec_next_check_in_sec: Math.floor(nextCheck),
      ...(Number.isFinite(Number(payload.dilution_target_l))
        ? { ec_dilution_target_l: Number(payload.dilution_target_l) }
        : {}),
      ...(Number.isFinite(Number(payload.dilution_progress_l))
        ? { ec_dilution_progress_l: Number(payload.dilution_progress_l) }
        : {}),
    },
  };
}

function validateDose(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const sequenceId = String(payload.sequence_id || '').trim();
  const nutrientName = String(payload.nutrient_name || '');
  const relayNumber = Number(payload.relay_number);
  const dosageMl = Number(payload.dosage_ml);
  const dosageTimeSeconds = Number(payload.dosage_time_seconds);
  const source = String(payload.source || 'auto_ec');

  if (!sequenceId) {
    return { ok: false, reason: 'sequence_id required' };
  }
  if (!Number.isInteger(relayNumber) || relayNumber < 0 || relayNumber > 15) {
    return { ok: false, reason: 'relay_number must be 0-15' };
  }
  if (!Number.isFinite(dosageMl) || dosageMl < 0) {
    return { ok: false, reason: 'dosage_ml must be >= 0' };
  }
  if (!Number.isFinite(dosageTimeSeconds) || dosageTimeSeconds < 0) {
    return { ok: false, reason: 'dosage_time_seconds must be >= 0' };
  }
  if (!DOSE_SOURCES.has(source)) {
    return { ok: false, reason: `invalid source: ${source}` };
  }

  const row = {
    device_id: deviceId,
    sequence_id: sequenceId,
    nutrient_name: nutrientName,
    relay_number: relayNumber,
    dosage_ml: Math.round(dosageMl * 1000) / 1000,
    dosage_time_seconds: Math.round(dosageTimeSeconds * 100) / 100,
    source,
  };

  if (payload.ec_before != null && Number.isFinite(Number(payload.ec_before))) {
    row.ec_before = Math.round(Number(payload.ec_before) * 100) / 100;
  }
  if (payload.ec_setpoint != null && Number.isFinite(Number(payload.ec_setpoint))) {
    row.ec_setpoint = Math.round(Number(payload.ec_setpoint) * 100) / 100;
  }

  return { ok: true, row };
}

function validateEcMetric(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const ecSetpoint = Number(payload.ec_setpoint);
  const ecActual = Number(payload.ec_actual);
  const ecError = Number(payload.ec_error);
  const dosageMl = Number(payload.dosage_ml ?? 0);
  const dosageTimeSeconds = Number(payload.dosage_time_seconds ?? 0);

  if (!Number.isFinite(ecSetpoint) || !Number.isFinite(ecActual) || !Number.isFinite(ecError)) {
    return { ok: false, reason: 'ec_setpoint/ec_actual/ec_error must be numbers' };
  }
  if (!Number.isFinite(dosageMl) || dosageMl < 0) {
    return { ok: false, reason: 'dosage_ml must be >= 0' };
  }
  if (!Number.isFinite(dosageTimeSeconds) || dosageTimeSeconds < 0) {
    return { ok: false, reason: 'dosage_time_seconds must be >= 0' };
  }

  const row = {
    device_id: deviceId,
    ec_setpoint: Math.round(ecSetpoint * 100) / 100,
    ec_actual: Math.round(ecActual * 100) / 100,
    ec_error: Math.round(ecError * 100) / 100,
    dosage_ml: Math.round(dosageMl * 1000) / 1000,
    dosage_time_seconds: Math.round(dosageTimeSeconds * 100) / 100,
    auto_enabled: Boolean(payload.auto_enabled),
    adjustment_needed: Boolean(payload.adjustment_needed),
    adjustment_applied: Boolean(payload.adjustment_applied),
  };

  if (payload.k_value != null && Number.isFinite(Number(payload.k_value))) {
    row.k_value = Number(payload.k_value);
  }
  if (payload.base_dose != null && Number.isFinite(Number(payload.base_dose))) {
    row.base_dose = Number(payload.base_dose);
  }
  if (payload.flow_rate != null && Number.isFinite(Number(payload.flow_rate))) {
    row.flow_rate = Number(payload.flow_rate);
  }
  if (payload.volume != null && Number.isFinite(Number(payload.volume))) {
    row.volume = Number(payload.volume);
  }
  if (payload.total_ml != null && Number.isFinite(Number(payload.total_ml))) {
    row.total_ml = Number(payload.total_ml);
  }
  if (payload.kp != null && Number.isFinite(Number(payload.kp))) {
    row.kp = Number(payload.kp);
  }
  if (payload.sequence_id) {
    row.sequence_id = String(payload.sequence_id).trim();
  }

  return { ok: true, row };
}

function validatePhMetric(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const phSetpoint = Number(payload.ph_setpoint);
  const phBeforeRaw = Number(payload.ph_before);
  let errorH = Number(payload.error_h ?? 0);
  const doseRealMl = Number(payload.dose_real_ml ?? 0);
  const doseIdealMl = Number(payload.dose_ideal_ml ?? 0);
  const dosageTimeSeconds = Number(payload.dosage_time_seconds ?? 0);

  if (!Number.isFinite(phSetpoint) || !Number.isFinite(phBeforeRaw)) {
    return { ok: false, reason: 'ph_setpoint/ph_before must be numbers' };
  }
  const phBefore = clampPhMetricColumn(phBeforeRaw);
  const phSetpointDb = clampPhMetricColumn(phSetpoint);
  errorH = sanitizeErrorH(phBeforeRaw, phSetpoint, errorH);
  if (phBeforeRaw !== phBefore) {
    console.log(
      `[bridge] ph_metric ${deviceId} ph_before clamped ${phBeforeRaw} â†’ ${phBefore} (numeric(8,3))`
    );
  }
  if (!Number.isFinite(doseRealMl) || doseRealMl < 0) {
    return { ok: false, reason: 'dose_real_ml must be >= 0' };
  }

  const doseIdealDb = clampDbNumeric(doseIdealMl, 9999999.999, 3);
  const doseRealDb = clampDbNumeric(doseRealMl, 9999999.999, 3);
  const dosageTimeDb = clampDbNumeric(dosageTimeSeconds, 99999999.99, 2);
  if (doseIdealMl !== doseIdealDb || doseRealMl !== doseRealDb) {
    console.log(
      `[bridge] ph_metric ${deviceId} dose clamped ideal=${doseIdealMl}â†’${doseIdealDb} real=${doseRealMl}â†’${doseRealDb}`
    );
  }

  const row = {
    device_id: deviceId,
    ph_setpoint: clampDbNumeric(phSetpointDb, 999.999, 3),
    ph_before: phBefore,
    error_h: errorH,
    dose_ideal_ml: doseIdealDb,
    dose_real_ml: doseRealDb,
    dosage_time_seconds: dosageTimeDb,
    auto_enabled: Boolean(payload.auto_enabled),
    adjustment_needed: Boolean(payload.adjustment_needed),
    adjustment_applied: Boolean(payload.adjustment_applied),
  };

  if (payload.direction && PH_DOSE_DIRECTIONS.has(String(payload.direction))) {
    row.direction = String(payload.direction);
  }
  if (payload.k_acid != null && Number.isFinite(Number(payload.k_acid))) {
    row.k_acid = Number(payload.k_acid);
  }
  if (payload.k_base != null && Number.isFinite(Number(payload.k_base))) {
    row.k_base = Number(payload.k_base);
  }
  if (payload.k_used != null && Number.isFinite(Number(payload.k_used))) {
    row.k_used = Number(payload.k_used);
  }
  if (payload.aggressiveness != null && Number.isFinite(Number(payload.aggressiveness))) {
    row.aggressiveness = clampDbNumeric(Number(payload.aggressiveness), 999.999, 3);
  }
  if (payload.sequence_id) {
    row.sequence_id = String(payload.sequence_id).trim();
  }

  return { ok: true, row };
}

function validatePhOperation(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const state = String(payload.ph_operation_state || '');
  if (!PH_OPERATION_STATES.has(state)) {
    return { ok: false, reason: `invalid ph_operation_state: ${state}` };
  }

  const remaining = Number(payload.ph_operation_remaining_sec);
  const nextCheck = Number(payload.ph_next_check_in_sec);
  const cycleRaw = payload.ph_operation_cycle_remaining_sec;
  let cycleRemaining =
    cycleRaw == null || cycleRaw === '' ? 0 : Number(cycleRaw);
  if (!Number.isFinite(remaining) || remaining < 0) {
    return { ok: false, reason: 'ph_operation_remaining_sec must be >= 0' };
  }
  if (!Number.isFinite(nextCheck) || nextCheck < 0) {
    return { ok: false, reason: 'ph_next_check_in_sec must be >= 0' };
  }
  if (!Number.isFinite(cycleRemaining) || cycleRemaining < 0) {
    return { ok: false, reason: 'ph_operation_cycle_remaining_sec must be >= 0' };
  }
  // Solo dose/recirc llevan ETA de ciclo; idle/check_pending → 0 (anti-huérfano).
  if (state === 'idle' || state === 'ph_check_pending') {
    cycleRemaining = 0;
  }

  return {
    ok: true,
    row: {
      device_id: deviceId,
      ph_operation_state: state,
      ph_operation_remaining_sec: Math.floor(remaining),
      ph_operation_cycle_remaining_sec: Math.floor(cycleRemaining),
      ph_next_check_in_sec: Math.floor(nextCheck),
    },
  };
}

function validatePhDose(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const sequenceId = String(payload.sequence_id || '').trim();
  const direction = String(payload.direction || '');
  const relayNumber = Number(payload.relay_number);
  const dosageMl = Number(payload.dosage_ml);
  const dosageTimeSeconds = Number(payload.dosage_time_seconds);
  const source = String(payload.source || 'auto_ph');

  if (!sequenceId) {
    return { ok: false, reason: 'sequence_id required' };
  }
  if (!PH_DOSE_DIRECTIONS.has(direction)) {
    return { ok: false, reason: `invalid direction: ${direction}` };
  }
  if (!Number.isInteger(relayNumber) || relayNumber < 0 || relayNumber > 15) {
    return { ok: false, reason: 'relay_number must be 0-15' };
  }
  if (!Number.isFinite(dosageMl) || dosageMl < 0) {
    return { ok: false, reason: 'dosage_ml must be >= 0' };
  }
  if (!Number.isFinite(dosageTimeSeconds) || dosageTimeSeconds < 0) {
    return { ok: false, reason: 'dosage_time_seconds must be >= 0' };
  }
  if (!PH_DOSE_SOURCES.has(source)) {
    return { ok: false, reason: `invalid source: ${source}` };
  }

  const row = {
    device_id: deviceId,
    sequence_id: sequenceId,
    direction,
    relay_number: relayNumber,
    dosage_ml: Math.round(dosageMl * 1000) / 1000,
    dosage_time_seconds: Math.round(dosageTimeSeconds * 100) / 100,
    source,
  };

  if (payload.ph_before != null && Number.isFinite(Number(payload.ph_before))) {
    row.ph_before = Math.round(Number(payload.ph_before) * 100) / 100;
  }
  if (payload.ph_setpoint != null && Number.isFinite(Number(payload.ph_setpoint))) {
    row.ph_setpoint = Math.round(Number(payload.ph_setpoint) * 100) / 100;
  }

  return { ok: true, row };
}

function validateStatus(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  if (typeof payload.online !== 'boolean') {
    return { ok: false, reason: 'online must be boolean' };
  }

  return { ok: true, online: payload.online };
}

function shouldThrottle(map, deviceId, intervalMs) {
  const now = Date.now();
  const last = map.get(deviceId) || 0;
  if (now - last < intervalMs) {
    return true;
  }
  map.set(deviceId, now);
  return false;
}

function shouldThrottleEcOperation(deviceId, row) {
  const prev = lastEcOperationSnapshotByDevice.get(deviceId);
  const now = Date.now();
  if (!prev) {
    return false;
  }
  if (prev.state !== row.ec_operation_state) {
    return false;
  }
  if (Math.abs(prev.remaining - row.ec_operation_remaining_sec) > 2) {
    return false;
  }
  const prevCycle = Number(prev.cycleRemaining ?? 0);
  const nextCycle = Number(row.ec_operation_cycle_remaining_sec ?? 0);
  if (Math.abs(prevCycle - nextCycle) > 2) {
    return false;
  }
  // Volumen A→B: no ahogar progreso de dilución (litros de sesión).
  const prevProgress = Number(prev.progressL);
  const nextProgress = Number(row.ec_dilution_progress_l);
  if (
    Number.isFinite(nextProgress) &&
    (!Number.isFinite(prevProgress) || Math.abs(nextProgress - prevProgress) >= 0.05)
  ) {
    return false;
  }
  const prevTarget = Number(prev.targetL);
  const nextTarget = Number(row.ec_dilution_target_l);
  if (
    Number.isFinite(nextTarget) &&
    (!Number.isFinite(prevTarget) || Math.abs(nextTarget - prevTarget) >= 0.01)
  ) {
    return false;
  }
  return now - prev.at < ecOperationThrottleMs;
}

function rememberEcOperation(deviceId, row) {
  lastEcOperationSnapshotByDevice.set(deviceId, {
    state: row.ec_operation_state,
    remaining: row.ec_operation_remaining_sec,
    cycleRemaining: row.ec_operation_cycle_remaining_sec,
    progressL: row.ec_dilution_progress_l,
    targetL: row.ec_dilution_target_l,
    at: Date.now(),
  });
}

function shouldThrottlePhOperation(deviceId, row) {
  const prev = lastPhOperationSnapshotByDevice.get(deviceId);
  const now = Date.now();
  if (!prev) {
    return false;
  }
  if (prev.state !== row.ph_operation_state) {
    return false;
  }
  if (Math.abs(prev.remaining - row.ph_operation_remaining_sec) > 2) {
    return false;
  }
  const prevCycle = Number(prev.cycleRemaining ?? 0);
  const nextCycle = Number(row.ph_operation_cycle_remaining_sec ?? 0);
  if (Math.abs(prevCycle - nextCycle) > 2) {
    return false;
  }
  return now - prev.at < phOperationThrottleMs;
}

function rememberPhOperation(deviceId, row) {
  lastPhOperationSnapshotByDevice.set(deviceId, {
    state: row.ph_operation_state,
    remaining: row.ph_operation_remaining_sec,
    cycleRemaining: row.ph_operation_cycle_remaining_sec,
    at: Date.now(),
  });
}

const HYDRO_INSERT_COLUMNS = new Set([
  'device_id',
  'water_level_ok',
  'level_1',
  'level_2',
  'level_3',
  'level_4',
  'water_level',
  'temperature',
  'temperature_raw',
  'ph',
  'ph_raw',
  'ph_display_clamped',
  'ec',
  'levels_simulated',
]);

function pickHydroInsertRow(row) {
  const out = {};
  for (const key of HYDRO_INSERT_COLUMNS) {
    const value = row[key];
    if (value !== undefined && value !== null) {
      out[key] = value;
    }
  }
  return out;
}

function hasHydroRowPayload(hydroRow, sensorFields) {
  if (!hydroRow) return false;
  if (typeof hydroRow.water_level_ok === 'boolean') return true;
  return hasHydroSensorPayload(hydroRow, sensorFields);
}

function hasHydroSensorPayload(hydroRow, sensorFields) {
  if (sensorFields) {
    return !!(sensorFields.hasPh || sensorFields.hasTemp || sensorFields.hasEc);
  }
  if (!hydroRow) return false;
  const finiteNonZero = (v) => {
    if (v == null) return false;
    const n = Number(v);
    return Number.isFinite(n) && n !== 0;
  };
  return (
    finiteNonZero(hydroRow.ph_raw) ||
    finiteNonZero(hydroRow.temperature_raw) ||
    finiteNonZero(hydroRow.ec) ||
    finiteNonZero(hydroRow.temperature)
  );
}

/** Legacy NOT NULL en Supabase â€” solo rellena columnas que faltan cuando hay PV real */
function applyLegacyHydroNotNullDefaults(row, sensorFields) {
  const out = { ...row };
  if (out.ph == null && out.ph_display_clamped != null) {
    out.ph = out.ph_display_clamped;
  } else if (out.ph == null && out.ph_raw != null) {
    const clamped = clampPhDisplay(out.ph_raw);
    if (clamped != null) out.ph = clamped;
  }
  return out;
}

async function insertHydro(row, sensorFields) {
  const payload = pickHydroInsertRow(applyLegacyHydroNotNullDefaults(row, sensorFields));
  const { error } = await supabase.from('hydro_measurements').insert(payload);
  if (error) {
    console.error(`[bridge] Supabase insert failed (${payload.device_id}):`, error.message);
    return false;
  }
  console.log(
    `[bridge] INSERT hydro_measurements ${payload.device_id} ph_raw=${payload.ph_raw ?? '-'} ph_disp=${payload.ph_display_clamped ?? payload.ph ?? '-'} ec=${payload.ec ?? '-'}`
  );
  return true;
}

async function insertEnvironment(row) {
  const preCheck = validateEnvironmentFields(row.temperature, row.humidity);
  if (!preCheck.ok) {
    return false;
  }

  const { error } = await supabase.from('environment_data').insert(row);
  if (error) {
    console.error(
      `[bridge] environment_data insert failed (${row.device_id}): ${error.message} | ` +
        `temp=${row.temperature} hum=${row.humidity}`
    );
    return false;
  }
  console.log(`[bridge] INSERT environment_data ${row.device_id} OK`);
  return true;
}

async function patchDeviceHealth(row) {
  const nowIso = new Date().toISOString();
  const patch = {
    wifi_rssi: row.wifi_rssi,
    free_heap: row.free_heap,
    uptime_seconds: row.uptime_seconds,
    reboot_count: row.reboot_count,
    firmware_version: row.firmware_version,
    ip_address: row.ip_address,
    last_seen: nowIso,
    is_online: true,
    updated_at: nowIso,
  };

  const { error } = await supabase
    .from('device_status')
    .update(patch)
    .eq('device_id', row.device_id);

  if (error) {
    console.error(`[bridge] device_status health patch failed (${row.device_id}):`, error.message);
    return false;
  }

  // 0 filas = device_id no existe en device_status (UI nunca verá Online)
  const { data: check, error: checkErr } = await supabase
    .from('device_status')
    .select('device_id, last_seen, is_online')
    .eq('device_id', row.device_id)
    .maybeSingle();
  if (checkErr) {
    console.warn(`[bridge] health verify ${row.device_id}:`, checkErr.message);
  } else if (!check) {
    console.warn(
      `[bridge] PATCH device_status ${row.device_id} no-op — fila ausente; crear device_status primero`
    );
    return false;
  }

  lastHeartbeatAtByDevice.set(row.device_id, Date.now());
  console.log(
    `[bridge] PATCH device_status ${row.device_id} heap=${row.free_heap} rssi=${row.wifi_rssi} reboot=${row.reboot_count} online=1`
  );
  return true;
}

async function ensureRelayMasterRow(deviceId) {
  const { data: existing, error: readErr } = await supabase
    .from('relay_master')
    .select('device_id')
    .eq('device_id', deviceId)
    .maybeSingle();

  if (readErr) {
    console.error(`[bridge] relay_master lookup failed (${deviceId}):`, readErr.message);
    return false;
  }
  if (existing) return true;

  const { data: ds, error: dsErr } = await supabase
    .from('device_status')
    .select('device_id, user_email, mac_address')
    .eq('device_id', deviceId)
    .maybeSingle();

  if (dsErr) {
    console.error(`[bridge] device_status lookup failed (${deviceId}):`, dsErr.message);
    return false;
  }
  if (!ds) {
    console.warn(
      `[bridge] relay_master row missing â€” device_status not found for ${deviceId} (register device first)`
    );
    return false;
  }

  const { error: insertErr } = await supabase.from('relay_master').insert({
    device_id: ds.device_id,
    user_email: ds.user_email,
    master_mac_address: ds.mac_address || 'unknown',
  });

  if (insertErr) {
    console.error(`[bridge] relay_master seed insert failed (${deviceId}):`, insertErr.message);
    return false;
  }

  console.log(`[bridge] INSERT relay_master seeded from device_status ${deviceId}`);
  return true;
}

async function patchRelayMasterOperation(deviceId, patch, logLabel, retryAfterSeed = true) {
  const { data, error } = await supabase
    .from('relay_master')
    .update(patch)
    .eq('device_id', deviceId)
    .select('device_id')
    .maybeSingle();

  if (error) {
    console.error(`[bridge] relay_master ${logLabel} patch failed (${deviceId}):`, error.message);
    return false;
  }

  if (!data) {
    if (retryAfterSeed && (await ensureRelayMasterRow(deviceId))) {
      return patchRelayMasterOperation(deviceId, patch, logLabel, false);
    }
    console.warn(`[bridge] relay_master ${logLabel} PATCH matched 0 rows (${deviceId})`);
    return false;
  }

  return true;
}

async function insertFlowSessionReading(row) {
  if (row.ec_dilution_progress_l == null && row.ec_dilution_target_l == null) {
    return true;
  }
  const isDiluting =
    row.ec_operation_state === 'diluting_draining' ||
    row.ec_operation_state === 'diluting_filling';
  if (!isDiluting && row.ec_dilution_progress_l == null) {
    return true;
  }

  const payload = {
    device_id: row.device_id,
    sensor_id: 0,
    role: 'dilution',
    phase: isDiluting ? row.ec_operation_state : null,
    session_liters: Number.isFinite(Number(row.ec_dilution_progress_l))
      ? Number(row.ec_dilution_progress_l)
      : 0,
    target_liters: Number.isFinite(Number(row.ec_dilution_target_l))
      ? Number(row.ec_dilution_target_l)
      : null,
    active: isDiluting,
  };

  const { error } = await supabase.from('hydro_flow_readings').insert(payload);
  if (error) {
    // Tabla puede no existir aún — no bloquear ec_operation.
    console.warn(
      `[bridge] hydro_flow_readings insert skipped (${row.device_id}):`,
      error.message
    );
    return false;
  }
  return true;
}

async function patchEcOperation(row) {
  const patch = {
    ec_operation_state: row.ec_operation_state,
    ec_operation_remaining_sec: row.ec_operation_remaining_sec,
    ec_operation_cycle_remaining_sec: row.ec_operation_cycle_remaining_sec ?? 0,
    ec_next_check_in_sec: row.ec_next_check_in_sec,
  };
  if (row.ec_dilution_target_l != null) {
    patch.ec_dilution_target_l = row.ec_dilution_target_l;
  }
  if (row.ec_dilution_progress_l != null) {
    patch.ec_dilution_progress_l = row.ec_dilution_progress_l;
  }

  const ok = await patchRelayMasterOperation(row.device_id, patch, 'ec_operation');
  if (!ok) return false;

  // Historial volumen A→B (no bloquea si falla).
  await insertFlowSessionReading(row);

  console.log(
    `[bridge] PATCH relay_master ${row.device_id} ec_operation=${row.ec_operation_state} rem=${row.ec_operation_remaining_sec}s cycle=${row.ec_operation_cycle_remaining_sec ?? 0}s`
  );
  return true;
}

async function patchPhOperation(row) {
  const patch = {
    ph_operation_state: row.ph_operation_state,
    ph_operation_remaining_sec: row.ph_operation_remaining_sec,
    ph_operation_cycle_remaining_sec: row.ph_operation_cycle_remaining_sec ?? 0,
    ph_next_check_in_sec: row.ph_next_check_in_sec,
  };

  const ok = await patchRelayMasterOperation(row.device_id, patch, 'ph_operation');
  if (!ok) return false;

  console.log(
    `[bridge] PATCH relay_master ${row.device_id} ph_operation=${row.ph_operation_state} rem=${row.ph_operation_remaining_sec}s cycle=${row.ph_operation_cycle_remaining_sec ?? 0}s next=${row.ph_next_check_in_sec}s`
  );
  return true;
}

/** Debounce por device: Realtime web reset + dose casi al mismo tiempo → 1 publish. */
const pumpQuantityPublishTimers = new Map();
const PUMP_QTY_PUBLISH_DEBOUNCE_MS = parseInt(
  process.env.PUMP_QTY_PUBLISH_DEBOUNCE_MS || '250',
  10
);

/**
 * Snapshot retained para el Master/HMI.
 * Contrato:
 *   { "v":1, "device_id":"ESP32_HIDRO_…", "pumps":[{"relay":0,"totalMl":12.5,"role":"ec"}, …] }
 * relay = índice 0..7 (igual que pump_quantity.relay_index / web).
 */
async function publishPumpQuantitySnapshot(deviceId) {
  if (!DEVICE_ID_RE.test(String(deviceId || ''))) return { ok: false, error: 'bad device' };

  const { data, error } = await supabase
    .from('pump_quantity')
    .select('relay_index, total_ml, role')
    .eq('device_id', deviceId)
    .order('relay_index', { ascending: true });

  if (error) {
    console.error(`[bridge] pump_quantity read ${deviceId}:`, error.message);
    return { ok: false, error: error.message };
  }

  const pumps = (data || []).map((row) => ({
    relay: Number(row.relay_index),
    totalMl: Number(row.total_ml) || 0,
    role: typeof row.role === 'string' ? row.role : 'other',
  }));

  const body = { v: 1, device_id: deviceId, pumps };
  const topic = `hidrowave/${deviceId}/pump_quantity`;
  const published = await publishMqttJson(client, topic, body, { retain: true });
  if (published.ok) {
    console.log(
      `[bridge] pump_quantity publish ${deviceId} pumps=${pumps.length} ` +
        pumps.map((p) => `r${p.relay}=${p.totalMl}`).join(' ')
    );
  } else {
    console.error(
      `[bridge] pump_quantity publish ${deviceId}:`,
      published.error || published.skipped
    );
  }
  return published;
}

function schedulePublishPumpQuantity(deviceId) {
  if (!DEVICE_ID_RE.test(String(deviceId || ''))) return;
  const prev = pumpQuantityPublishTimers.get(deviceId);
  if (prev) clearTimeout(prev);
  const t = setTimeout(() => {
    pumpQuantityPublishTimers.delete(deviceId);
    publishPumpQuantitySnapshot(deviceId).catch((e) => {
      console.error(`[bridge] pump_quantity publish error ${deviceId}:`, e.message);
    });
  }, PUMP_QTY_PUBLISH_DEBOUNCE_MS);
  pumpQuantityPublishTimers.set(deviceId, t);
}

function startPumpQuantityRealtime() {
  const channel = supabase
    .channel('bridge-pump-quantity')
    .on(
      'postgres_changes',
      { event: '*', schema: 'public', table: 'pump_quantity' },
      (payload) => {
        const row = payload.new || payload.old || {};
        const deviceId = row.device_id;
        if (!deviceId) return;
        // Cubre reset desde la web (RPC) y cualquier UPDATE/INSERT externo
        schedulePublishPumpQuantity(deviceId);
      }
    )
    .subscribe((status) => {
      console.log(`[bridge] realtime pump_quantity ${status}`);
    });
  return channel;
}

async function incrementPumpQuantity({ deviceId, relayIndex, ml, sequenceId, role }) {
  const dosageMl = Number(ml);
  if (!Number.isFinite(dosageMl) || dosageMl <= 0) return true;
  if (!sequenceId) return true;
  if (!Number.isInteger(relayIndex) || relayIndex < 0 || relayIndex > 7) return true;

  const { error } = await supabase.rpc('increment_pump_quantity', {
    p_device_id: deviceId,
    p_relay_index: relayIndex,
    p_ml: dosageMl,
    p_sequence_id: String(sequenceId),
    p_role: role || 'other',
  });
  if (error) {
    console.error(
      `[bridge] increment_pump_quantity failed (${deviceId} r${relayIndex}):`,
      error.message
    );
    return false;
  }
  console.log(
    `[bridge] pump_quantity +${dosageMl}ml ${deviceId} r${relayIndex} seq=${sequenceId}`
  );
  // Downlink para paridad HMI (Master aún no escucha → Paso 2)
  schedulePublishPumpQuantity(deviceId);
  return true;
}

async function insertDose(row) {
  const { error } = await supabase.from('nutrient_dosages').upsert(row, {
    onConflict: 'device_id,sequence_id,nutrient_name,relay_number',
    ignoreDuplicates: true,
  });
  if (error) {
    console.error(`[bridge] nutrient_dosages insert failed (${row.device_id}):`, error.message);
    return false;
  }
  console.log(
    `[bridge] INSERT nutrient_dosages ${row.device_id} ${row.nutrient_name} ${row.dosage_ml}ml seq=${row.sequence_id}`
  );
  await incrementPumpQuantity({
    deviceId: row.device_id,
    relayIndex: Number(row.relay_number),
    ml: row.dosage_ml,
    sequenceId: row.sequence_id,
    role: 'ec',
  });
  return true;
}

async function insertPhDose(row) {
  const { error } = await supabase.from('ph_dosages').upsert(row, {
    onConflict: 'device_id,sequence_id,direction,relay_number',
    ignoreDuplicates: true,
  });
  if (error) {
    console.error(`[bridge] ph_dosages insert failed (${row.device_id}):`, error.message);
    return false;
  }
  console.log(
    `[bridge] INSERT ph_dosages ${row.device_id} ${row.direction} ${row.dosage_ml}ml seq=${row.sequence_id}`
  );
  const dir = String(row.direction || '').toLowerCase();
  const role = dir === 'up' || dir === 'ph_up' ? 'ph_up' : dir === 'down' || dir === 'ph_down' ? 'ph_down' : 'other';
  await incrementPumpQuantity({
    deviceId: row.device_id,
    relayIndex: Number(row.relay_number),
    ml: row.dosage_ml,
    sequenceId: row.sequence_id,
    role,
  });
  return true;
}

async function insertEcMetric(row) {
  const { error } = await supabase.from('ec_controller_metrics').insert(row);
  if (error) {
    console.error(`[bridge] ec_controller_metrics insert failed (${row.device_id}):`, error.message);
    return false;
  }
  console.log(
    `[bridge] INSERT ec_controller_metrics ${row.device_id} err=${row.ec_error} u(t)=${row.dosage_ml}ml`
  );
  return true;
}

async function insertPhMetric(row) {
  const { error } = await supabase.from('ph_controller_metrics').insert(row);
  if (error) {
    console.error(
      `[bridge] ph_controller_metrics insert failed (${row.device_id}):`,
      error.message,
      JSON.stringify(row)
    );
    return false;
  }
  console.log(
    `[bridge] INSERT ph_controller_metrics ${row.device_id} u(t)=${row.dose_real_ml}ml`
  );
  return true;
}

async function patchOnline(deviceId, online) {
  const patch = online
    ? { is_online: true, last_seen: new Date().toISOString() }
    : { is_online: false };

  const { error } = await supabase
    .from('device_status')
    .update(patch)
    .eq('device_id', deviceId);

  if (error) {
    console.error(`[bridge] status patch failed (${deviceId}):`, error.message);
    return false;
  }

  if (online) {
    lastHeartbeatAtByDevice.set(deviceId, Date.now());
  } else {
    lastHeartbeatAtByDevice.delete(deviceId);
  }

  console.log(`[bridge] device_status ${deviceId} is_online=${online}`);
  return true;
}

async function handleTelemetry(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'telemetry');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateTelemetry(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  // Niveles siempre: el throttle 30s no debe dejar device_status en 2/4 mientras el Master ya es medio_alto.
  if (validated.deviceStatusPatch) {
    await patchDeviceLevel(deviceId, validated.deviceStatusPatch);
  }

  if (shouldThrottle(lastTelemetryInsertByDevice, deviceId, telemetryThrottleMs)) {
    console.log(`[bridge] Throttled telemetry hydro/env ${deviceId} (< ${telemetryThrottleMs}ms)`);
    return;
  }

  if (hasHydroRowPayload(validated.hydroRow, validated.sensorFields)) {
    await insertHydro(validated.hydroRow, validated.sensorFields);
  } else {
    console.log(`[bridge] telemetry ${deviceId} — skip hydro (sem niveles/sensores)`);
  }
  if (validated.envReceived) {
    logEnvironmentValues(
      deviceId,
      validated.envReceived.airTemp,
      validated.envReceived.humidity
    );
  }
  if (validated.envRow) {
    await insertEnvironment(validated.envRow);
  }
}

/** Evento on-change L1–L4 — solo PATCH device_status (sin throttle 30s de hydro). */
async function handleLevels(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'levels');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  if (payload.device_id && String(payload.device_id) !== deviceId) {
    console.warn(`[bridge] Rejected ${topic}: device_id mismatch`);
    return;
  }

  const patch = buildLevelDeviceStatusPatch(payload);
  if (!patch) {
    console.warn(`[bridge] Rejected ${topic}: no level fields`);
    return;
  }

  if (typeof payload.water_level_ok !== 'boolean') {
    console.warn(`[bridge] Rejected ${topic}: water_level_ok must be boolean`);
    return;
  }

  // Anti-flood: si el estado cambió, nunca descartar (cura 2/4 vs medio_alto en Master).
  const prev = lastLevelsPayloadByDevice.get(deviceId);
  const fingerprint = [
    patch.level_1,
    patch.level_2,
    patch.level_3,
    patch.level_4,
    patch.water_level,
    patch.water_level_ok,
  ].join('|');
  const sameAsPrev = prev === fingerprint;
  if (sameAsPrev && shouldThrottle(lastLevelsEventByDevice, deviceId, levelsEventThrottleMs)) {
    console.log(
      `[bridge] Throttled levels ${deviceId} (< ${levelsEventThrottleMs}ms anti-flood)`
    );
    return;
  }
  lastLevelsPayloadByDevice.set(deviceId, fingerprint);

  await patchDeviceLevel(deviceId, patch);
}

async function handleHeartbeat(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'heartbeat');
  if (!deviceId) return;
  if (isValidDeviceId(deviceId)) {
    catalogDevices.add(deviceId);
  }

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateHeartbeat(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  if (shouldThrottle(lastHeartbeatUpsertByDevice, deviceId, heartbeatThrottleMs)) {
    console.log(`[bridge] Throttled heartbeat ${deviceId} (< ${heartbeatThrottleMs}ms)`);
    lastHeartbeatAtByDevice.set(deviceId, Date.now());
    return;
  }

  const ok = await patchDeviceHealth(validated.row);
  if (!ok) {
    console.warn(
      `[bridge] heartbeat OK en MQTT pero PATCH device_status FALLÓ — UI Master puede quedar Offline (${deviceId})`
    );
  }
  await noteDeviceOwnerEmail(deviceId);
}

async function handleEcOperation(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'ec_operation');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateEcOperation(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  if (shouldThrottleEcOperation(deviceId, validated.row)) {
    console.log(`[bridge] Throttled ec_operation ${deviceId} (redundant)`);
    return;
  }

  const ok = await patchEcOperation(validated.row);
  if (ok) {
    rememberEcOperation(deviceId, validated.row);
  }
}

function validateEcDilution(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const sequenceId = String(payload.sequence_id || '').trim();
  const source = String(payload.source || 'auto');
  const volumeTarget = Number(payload.volume_target_l);
  const volumeMeasured = Number(payload.volume_measured_l);

  if (!sequenceId) {
    return { ok: false, reason: 'sequence_id required' };
  }
  if (!EC_DILUTION_SOURCES.has(source)) {
    return { ok: false, reason: `invalid source: ${source}` };
  }
  if (!Number.isFinite(volumeTarget) || volumeTarget < 0) {
    return { ok: false, reason: 'volume_target_l invalid' };
  }
  if (!Number.isFinite(volumeMeasured) || volumeMeasured < 0) {
    return { ok: false, reason: 'volume_measured_l invalid' };
  }

  return {
    ok: true,
    row: {
      device_id: deviceId,
      sequence_id: sequenceId,
      source,
      ec_before: payload.ec_before != null ? Number(payload.ec_before) : null,
      ec_setpoint: payload.ec_setpoint != null ? Number(payload.ec_setpoint) : null,
      volume_target_l: Math.round(volumeTarget * 1000) / 1000,
      volume_measured_l: Math.round(volumeMeasured * 1000) / 1000,
      drain_duration_s:
        payload.drain_duration_s != null ? Number(payload.drain_duration_s) : null,
      fill_duration_s:
        payload.fill_duration_s != null ? Number(payload.fill_duration_s) : null,
    },
  };
}

async function insertEcDilution(row) {
  const payload = {
    device_id: row.device_id,
    sequence_id: row.sequence_id,
    source: row.source,
    volume_target_l: row.volume_target_l,
    volume_measured_l: row.volume_measured_l,
  };
  if (row.ec_before != null && Number.isFinite(row.ec_before)) {
    payload.ec_before = row.ec_before;
  }
  if (row.ec_setpoint != null && Number.isFinite(row.ec_setpoint)) {
    payload.ec_setpoint = row.ec_setpoint;
  }
  if (row.drain_duration_s != null && Number.isFinite(row.drain_duration_s)) {
    payload.drain_duration_s = row.drain_duration_s;
  }
  if (row.fill_duration_s != null && Number.isFinite(row.fill_duration_s)) {
    payload.fill_duration_s = row.fill_duration_s;
  }

  const { error } = await supabase.from('ec_dilution_events').insert(payload);
  if (error) {
    console.error(`[bridge] ec_dilution_events insert failed (${row.device_id}):`, error.message);
    return false;
  }
  console.log(
    `[bridge] INSERT ec_dilution_events ${row.device_id} vol=${row.volume_measured_l}L src=${row.source}`
  );
  return true;
}

async function handleEcDilution(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'ec_dilution');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateEcDilution(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await insertEcDilution(validated.row);
}

async function handleDose(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'dose');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateDose(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await insertDose(validated.row);
}

async function handlePhOperation(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'ph_operation');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validatePhOperation(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  if (shouldThrottlePhOperation(deviceId, validated.row)) {
    console.log(`[bridge] Throttled ph_operation ${deviceId} (redundant)`);
    return;
  }

  const ok = await patchPhOperation(validated.row);
  if (ok) {
    rememberPhOperation(deviceId, validated.row);
  }
}

async function handlePhDose(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'ph_dose');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validatePhDose(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await insertPhDose(validated.row);
}

async function handleEcMetric(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'ec_metric');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateEcMetric(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await insertEcMetric(validated.row);
}

async function handlePhMetric(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'ph_metric');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validatePhMetric(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await insertPhMetric(validated.row);
}

function validateEcNutrients(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;
  if (!Array.isArray(payload.nutrients)) {
    return { ok: false, reason: 'nutrients must be an array' };
  }
  if (payload.nutrients.length > 16) {
    return { ok: false, reason: 'nutrients length > 16' };
  }
  const nutrients = [];
  for (const item of payload.nutrients) {
    if (!item || typeof item.name !== 'string' || item.name.length === 0 || item.name.length > 32) {
      return { ok: false, reason: 'nutrient name invalid' };
    }
    if (item.name.startsWith('pump_r')) {
      continue;
    }
    const relay = Number(item.relay);
    if (!Number.isInteger(relay) || relay < 0 || relay > 7) {
      return { ok: false, reason: 'relay must be integer 0..7' };
    }
    const mlPerLiter = Number(item.mlPerLiter);
    if (!Number.isFinite(mlPerLiter) || mlPerLiter < 0) {
      return { ok: false, reason: 'mlPerLiter must be finite number >= 0' };
    }
    const row = {
      name: item.name,
      relay,
      mlPerLiter,
      active: item.active !== false && mlPerLiter > 0,
    };
    if (item.flowRate !== undefined && item.flowRate !== null) {
      const flowRate = Number(item.flowRate);
      if (!Number.isFinite(flowRate) || flowRate <= 0) {
        return { ok: false, reason: 'flowRate must be finite number > 0' };
      }
      row.flowRate = flowRate;
    }
    nutrients.push(row);
  }
  return { ok: true, row: { deviceId, nutrients } };
}

async function patchEcConfigNutrients(row) {
  const nowIso = new Date().toISOString();
  const { error } = await supabase
    .from('ec_config_view')
    .update({ nutrients: row.nutrients, updated_at: nowIso })
    .eq('device_id', row.deviceId);

  if (error) {
    console.error(`[bridge] ec_nutrients PATCH failed (${row.deviceId}):`, error.message);
    return false;
  }
  console.log(`[bridge] ec_nutrients PATCH ec_config_view ${row.deviceId} n=${row.nutrients.length}`);
  return true;
}

async function handleEcNutrients(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'ec_nutrients');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateEcNutrients(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await patchEcConfigNutrients(validated.row);
}

async function handleEcGain(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'ec_gain');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateEcGain(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await patchEcConfigGain(validated.row);
}

async function handlePhGain(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'ph_gain');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validatePhGain(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await patchPhConfigGain(validated.row);
}

function validateEcGain(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const kValue = Number(payload.k_value);
  if (!Number.isFinite(kValue) || kValue <= 0) {
    return { ok: false, reason: 'k_value must be finite number > 0' };
  }

  return {
    ok: true,
    row: { deviceId, k_value: kValue },
  };
}

function validatePhGain(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const kAcid = Number(payload.k_acid);
  const kBase = Number(payload.k_base);
  if (!Number.isFinite(kAcid) || kAcid <= 0) {
    return { ok: false, reason: 'k_acid must be finite number > 0' };
  }
  if (!Number.isFinite(kBase) || kBase <= 0) {
    return { ok: false, reason: 'k_base must be finite number > 0' };
  }

  return {
    ok: true,
    row: { deviceId, k_acid: kAcid, k_base: kBase },
  };
}

function validateAutoSwitch(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const row = { deviceId };
  if (Object.prototype.hasOwnProperty.call(payload, 'auto_ec')) {
    if (typeof payload.auto_ec !== 'boolean') {
      return { ok: false, reason: 'auto_ec must be boolean' };
    }
    row.auto_ec = payload.auto_ec;
  }
  if (Object.prototype.hasOwnProperty.call(payload, 'auto_ph')) {
    if (typeof payload.auto_ph !== 'boolean') {
      return { ok: false, reason: 'auto_ph must be boolean' };
    }
    row.auto_ph = payload.auto_ph;
  }
  if (row.auto_ec === undefined && row.auto_ph === undefined) {
    return { ok: false, reason: 'auto_ec or auto_ph required' };
  }
  return { ok: true, row };
}

async function patchAutoSwitch(row) {
  const nowIso = new Date().toISOString();
  if (row.auto_ec !== undefined) {
    const { error } = await supabase
      .from('ec_config_view')
      .update({ auto_enabled: row.auto_ec, updated_at: nowIso })
      .eq('device_id', row.deviceId);
    if (error) {
      console.error(`[bridge] auto_switch EC PATCH failed (${row.deviceId}):`, error.message);
      return false;
    }
    console.log(`[bridge] auto_switch EC ${row.deviceId} auto_enabled=${row.auto_ec}`);
  }
  if (row.auto_ph !== undefined) {
    const { error } = await supabase
      .from('ph_config_view')
      .update({ auto_enabled: row.auto_ph, updated_at: nowIso })
      .eq('device_id', row.deviceId);
    if (error) {
      console.error(`[bridge] auto_switch pH PATCH failed (${row.deviceId}):`, error.message);
      return false;
    }
    console.log(`[bridge] auto_switch pH ${row.deviceId} auto_enabled=${row.auto_ph}`);
  }
  return true;
}

function validatePhMl(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const row = { deviceId };
  if (Object.prototype.hasOwnProperty.call(payload, 'ml_per_ph_unit_acid')) {
    const n = Number(payload.ml_per_ph_unit_acid);
    if (!Number.isFinite(n) || n <= 0) {
      return { ok: false, reason: 'ml_per_ph_unit_acid must be a number > 0' };
    }
    row.ml_per_ph_unit_acid = n;
  }
  if (Object.prototype.hasOwnProperty.call(payload, 'ml_per_ph_unit_base')) {
    const n = Number(payload.ml_per_ph_unit_base);
    if (!Number.isFinite(n) || n <= 0) {
      return { ok: false, reason: 'ml_per_ph_unit_base must be a number > 0' };
    }
    row.ml_per_ph_unit_base = n;
  }
  if (row.ml_per_ph_unit_acid === undefined && row.ml_per_ph_unit_base === undefined) {
    return { ok: false, reason: 'ml_per_ph_unit_acid or ml_per_ph_unit_base required' };
  }
  return { ok: true, row };
}

async function patchPhMl(row) {
  const nowIso = new Date().toISOString();
  const patch = { updated_at: nowIso };
  if (row.ml_per_ph_unit_acid !== undefined) patch.ml_per_ph_unit_acid = row.ml_per_ph_unit_acid;
  if (row.ml_per_ph_unit_base !== undefined) patch.ml_per_ph_unit_base = row.ml_per_ph_unit_base;
  const { error } = await supabase
    .from('ph_config_view')
    .update(patch)
    .eq('device_id', row.deviceId);
  if (error) {
    console.error(`[bridge] ph_ml PATCH failed (${row.deviceId}):`, error.message);
    return false;
  }
  console.log(
    `[bridge] ph_ml ${row.deviceId} acid=${row.ml_per_ph_unit_acid ?? '-'} base=${row.ml_per_ph_unit_base ?? '-'}`
  );
  return true;
}

async function handlePhMl(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'ph_ml');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validatePhMl(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await patchPhMl(validated.row);
}

async function handleAutoSwitch(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'auto_switch');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateAutoSwitch(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await patchAutoSwitch(validated.row);
}

function finiteOrUndef(value) {
  const n = typeof value === 'number' ? value : Number(value);
  return Number.isFinite(n) ? n : undefined;
}

function clampOrUndef(value, min, max) {
  const n = finiteOrUndef(value);
  if (n === undefined) return undefined;
  return Math.min(max, Math.max(min, n));
}

function positiveIntOrUndef(value, max) {
  const n = finiteOrUndef(value);
  if (n === undefined) return undefined;
  const i = Math.floor(n);
  if (i < 1) return undefined;
  return Math.min(max, i);
}

function boolOrUndef(value) {
  return typeof value === 'boolean' ? value : undefined;
}

/** Relé 0..7, null si el HMI no tiene bomba, undefined si el campo no vino. */
function macOrSkip(payload, key) {
  if (!Object.prototype.hasOwnProperty.call(payload, key)) return undefined;
  const value = payload[key];
  if (typeof value !== 'string') return undefined;
  const mac = value.trim().toUpperCase();
  if (!/^([0-9A-F]{2}:){5}[0-9A-F]{2}$/.test(mac)) return undefined;
  return mac;
}

function mateListOrSkip(payload, key) {
  if (!Object.prototype.hasOwnProperty.call(payload, key)) return undefined;
  if (!Array.isArray(payload[key])) return undefined;
  const out = [];
  for (const item of payload[key]) {
    const n = Math.floor(Number(item));
    if (!Number.isInteger(n) || n < 0 || n > 7 || out.includes(n)) continue;
    out.push(n);
    if (out.length >= 3) break;
  }
  return out;
}

function hmiRelayOrSkip(payload, key) {
  if (!Object.prototype.hasOwnProperty.call(payload, key)) return undefined;
  const value = payload[key];
  if (value === null) return null;
  const n = Number(value);
  if (!Number.isInteger(n) || n < 0 || n > 7) return undefined;
  return n;
}

function validateHmiLoop(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const ec = {};
  const ph = {};
  const volume = clampOrUndef(payload.volume, 0.1, 100000);
  if (volume !== undefined) {
    ec.volume = volume;
    ph.volume = volume;
  }
  const tempo = positiveIntOrUndef(payload.tempo_recirculacao, 86400);
  if (tempo !== undefined) {
    ec.tempo_recirculacao = tempo;
    ph.tempo_recirculacao = tempo;
  }
  const pulseMl = clampOrUndef(payload.pulse_ml, 0.05, 50);
  if (pulseMl !== undefined) {
    ec.pulse_ml = pulseMl;
    ph.pulse_ml = pulseMl;
  }
  const pulseGap = clampOrUndef(payload.pulse_gap_sec, 0, 120);
  if (pulseGap !== undefined) {
    ec.pulse_gap_sec = pulseGap;
    ph.pulse_gap_sec = pulseGap;
  }
  const ivEc = positiveIntOrUndef(payload.intervalo_auto_ec, 86400);
  if (ivEc !== undefined) ec.intervalo_auto_ec = ivEc;
  const ivPh = positiveIntOrUndef(payload.intervalo_auto_ph, 86400);
  if (ivPh !== undefined) ph.intervalo_auto_ph = ivPh;
  const aEc = clampOrUndef(payload.aggressiveness_ec, 0.05, 1);
  if (aEc !== undefined) ec.aggressiveness = aEc;
  const aPh = clampOrUndef(payload.aggressiveness_ph, 0.05, 1);
  if (aPh !== undefined) ph.aggressiveness = aPh;
  const consEc = boolOrUndef(payload.consumo_ec_24h);
  if (consEc !== undefined) ec.consumo_24h = consEc;
  const consPh = boolOrUndef(payload.consumo_ph_24h);
  if (consPh !== undefined) ph.consumo_24h = consPh;
  const ecSp = clampOrUndef(payload.ec_setpoint, 0, 20000);
  if (ecSp !== undefined) ec.ec_setpoint = ecSp;
  const ecTol = clampOrUndef(payload.tolerance, 1, 5000);
  if (ecTol !== undefined) ec.tolerance = ecTol;
  const phSp = clampOrUndef(payload.ph_setpoint, 0, 14);
  if (phSp !== undefined) ph.ph_setpoint = phSp;
  const phTol = clampOrUndef(payload.ph_tolerance, 0.01, 2);
  if (phTol !== undefined) ph.ph_tolerance = phTol;
  const autoEc = boolOrUndef(payload.auto_ec);
  if (autoEc !== undefined) ec.auto_enabled = autoEc;
  const autoPh = boolOrUndef(payload.auto_ph);
  if (autoPh !== undefined) ph.auto_enabled = autoPh;
  const dilAuto = boolOrUndef(payload.dilution_auto_enabled);
  if (dilAuto !== undefined) ec.dilution_auto_enabled = dilAuto;
  const dilDrain = hmiRelayOrSkip(payload, 'dilution_drain_relay');
  if (dilDrain !== undefined) ec.dilution_drain_relay = dilDrain;
  const dilFill = hmiRelayOrSkip(payload, 'dilution_fill_relay');
  if (dilFill !== undefined) ec.dilution_fill_relay = dilFill;
  const dilDrainMac = macOrSkip(payload, 'dilution_drain_slave_mac');
  if (dilDrainMac !== undefined) ec.dilution_drain_slave_mac = dilDrainMac;
  const dilFillMac = macOrSkip(payload, 'dilution_fill_slave_mac');
  if (dilFillMac !== undefined) ec.dilution_fill_slave_mac = dilFillMac;
  const dilDrainMates = mateListOrSkip(payload, 'dilution_drain_mates');
  if (dilDrainMates !== undefined) ec.dilution_drain_mates = dilDrainMates;
  const dilFillMates = mateListOrSkip(payload, 'dilution_fill_mates');
  if (dilFillMates !== undefined) ec.dilution_fill_mates = dilFillMates;

  const relayUp = hmiRelayOrSkip(payload, 'relay_ph_up');
  const relayDown = hmiRelayOrSkip(payload, 'relay_ph_down');
  if (relayUp !== undefined && relayDown !== undefined && relayUp !== relayDown) {
    ph.relay_ph_up = relayUp;
    ph.relay_ph_down = relayDown;
  }

  if (Object.keys(ec).length === 0 && Object.keys(ph).length === 0) {
    return { ok: false, reason: 'no writable fields' };
  }
  return { ok: true, row: { deviceId, ec, ph } };
}

async function patchHmiLoop(row) {
  const nowIso = new Date().toISOString();
  const jobs = [];
  if (Object.keys(row.ec).length > 0) {
    jobs.push(
      supabase
        .from('ec_config_view')
        .update({ ...row.ec, updated_at: nowIso })
        .eq('device_id', row.deviceId)
        .then(({ error }) => {
          if (error) {
            console.error(`[bridge] hmi_loop EC PATCH failed (${row.deviceId}):`, error.message);
            return false;
          }
          return true;
        })
    );
  }
  if (Object.keys(row.ph).length > 0) {
    jobs.push(
      supabase
        .from('ph_config_view')
        .update({ ...row.ph, updated_at: nowIso })
        .eq('device_id', row.deviceId)
        .then(({ error }) => {
          if (error) {
            console.error(`[bridge] hmi_loop pH PATCH failed (${row.deviceId}):`, error.message);
            return false;
          }
          return true;
        })
    );
  }
  const results = await Promise.all(jobs);
  const ok = results.every(Boolean);
  if (ok) {
    console.log(
      `[bridge] hmi_loop ${row.deviceId} ecA=${row.ec.aggressiveness ?? '-'} phA=${row.ph.aggressiveness ?? '-'} consEc=${row.ec.consumo_24h ?? '-'} consPh=${row.ph.consumo_24h ?? '-'} dX=${JSON.stringify(row.ec.dilution_drain_mates ?? [])} fX=${JSON.stringify(row.ec.dilution_fill_mates ?? [])}`
    );
  }
  return ok;
}

const EC_RETAIN_KEYS = [
  'base_dose',
  'volume',
  'total_ml',
  'kp',
  'ec_setpoint',
  'tolerance',
  'auto_enabled',
  'intervalo_auto_ec',
  'tempo_recirculacao',
  'dilution_auto_enabled',
  'dilution_drain_relay',
  'dilution_fill_relay',
  'dilution_drain_slave_mac',
  'dilution_fill_slave_mac',
  'dilution_drain_mates',
  'dilution_fill_mates',
  'dilution_max_volume_l',
  'flowmeter_pulses_per_liter',
  'dilution_fill_flow_lps',
  'aggressiveness',
  'consumo_24h',
  'pulse_ml',
  'pulse_gap_sec',
];

const PH_RETAIN_KEYS = [
  'ph_setpoint',
  'ph_tolerance',
  'flow_rate_ph_up',
  'flow_rate_ph_down',
  'volume',
  'ml_per_ph_unit',
  'ml_per_ph_unit_acid',
  'ml_per_ph_unit_base',
  'relay_ph_up',
  'relay_ph_down',
  'auto_enabled',
  'intervalo_auto_ph',
  'tempo_recirculacao',
  'aggressiveness',
  'consumo_24h',
  'pulse_ml',
  'pulse_gap_sec',
  'gain_alpha',
];

/** La fila ya parcheada vuelve al MQTT retenido. Al reconectar, el Master lee la misma verdad. */
async function republishRetainedConfig(deviceId, kind) {
  const table = kind === 'ec' ? 'ec_config_view' : 'ph_config_view';
  const keys = kind === 'ec' ? EC_RETAIN_KEYS : PH_RETAIN_KEYS;
  const { data, error } = await supabase
    .from(table)
    .select('*')
    .eq('device_id', deviceId)
    .maybeSingle();
  if (error || !data) {
    console.error(
      `[bridge] hmi_loop retain fetch ${kind} ${deviceId}:`,
      error?.message || 'ausente'
    );
    return;
  }
  const body = { v: 1, device_id: deviceId };
  for (const key of keys) {
    if (data[key] === undefined) continue;
    if (
      (key === 'dilution_drain_mates' || key === 'dilution_fill_mates') &&
      !Array.isArray(data[key])
    ) {
      continue;
    }
    body[key] = data[key];
  }
  const topic = `hidrowave/${deviceId}/${kind}/config`;
  const published = await publishMqttJson(client, topic, body, { retain: true });
  console.log(`[bridge] hmi_loop retain ${kind} ${deviceId} ok=${published.ok}`);
}

async function handleHmiLoop(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'hmi_loop');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateHmiLoop(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  const patched = await patchHmiLoop(validated.row);
  if (!patched) return;
  await republishRetainedConfig(validated.row.deviceId, 'ec');
  await republishRetainedConfig(validated.row.deviceId, 'ph');
}

async function patchEcConfigGain(row) {
  const nowIso = new Date().toISOString();
  const { error } = await supabase
    .from('ec_config_view')
    .update({ k_value: row.k_value, updated_at: nowIso })
    .eq('device_id', row.deviceId);

  if (error) {
    console.error(`[bridge] ec_gain PATCH failed (${row.deviceId}):`, error.message);
    return false;
  }
  console.log(`[bridge] ec_gain PATCH ec_config_view ${row.deviceId} k_value=${row.k_value}`);
  return true;
}

async function patchPhConfigGain(row) {
  const nowIso = new Date().toISOString();
  const { error } = await supabase
    .from('ph_config_view')
    .update({
      k_acid: row.k_acid,
      k_base: row.k_base,
      reset_k_gains: false,
      updated_at: nowIso,
    })
    .eq('device_id', row.deviceId);

  if (error) {
    console.error(`[bridge] ph_gain PATCH failed (${row.deviceId}):`, error.message);
    return false;
  }
  console.log(
    `[bridge] ph_gain PATCH ph_config_view ${row.deviceId} k_acid=${row.k_acid} k_base=${row.k_base}`
  );
  return true;
}

function phRelayOrNull(value) {
  if (value === null || value === undefined) return { ok: true, relay: null };
  const n = Number(value);
  if (!Number.isInteger(n) || n < 0 || n > 7) return { ok: false, relay: null };
  return { ok: true, relay: n };
}

function validatePhFlow(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const flowUp = Number(payload.flow_rate_ph_up);
  const flowDown = Number(payload.flow_rate_ph_down);
  const relayUpParsed = phRelayOrNull(payload.relay_ph_up);
  const relayDownParsed = phRelayOrNull(payload.relay_ph_down);
  const relayUp = relayUpParsed.relay;
  const relayDown = relayDownParsed.relay;
  if (!Number.isFinite(flowUp) || flowUp <= 0) {
    return { ok: false, reason: 'flow_rate_ph_up must be finite number > 0' };
  }
  if (!Number.isFinite(flowDown) || flowDown <= 0) {
    return { ok: false, reason: 'flow_rate_ph_down must be finite number > 0' };
  }
  if (!relayUpParsed.ok) {
    return { ok: false, reason: 'relay_ph_up must be integer 0..7 or null' };
  }
  if (!relayDownParsed.ok) {
    return { ok: false, reason: 'relay_ph_down must be integer 0..7 or null' };
  }
  if (relayUp != null && relayUp === relayDown) {
    return { ok: false, reason: 'relay_ph_up and relay_ph_down must differ' };
  }

  const release = [];
  if (payload.release != null) {
    if (!Array.isArray(payload.release) || payload.release.length > 8) {
      return { ok: false, reason: 'release must be an array of at most 8 relays' };
    }
    for (const item of payload.release) {
      const n = Number(item);
      if (!Number.isInteger(n) || n < 0 || n > 7) {
        return { ok: false, reason: 'release relay must be integer 0..7' };
      }
      if (!release.includes(n)) release.push(n);
    }
  }

  return {
    ok: true,
    row: {
      deviceId,
      flow_rate_ph_up: flowUp,
      flow_rate_ph_down: flowDown,
      relay_ph_up: relayUp,
      relay_ph_down: relayDown,
      release,
    },
  };
}

async function patchPhConfigFlow(row) {
  const nowIso = new Date().toISOString();
  const { error } = await supabase
    .from('ph_config_view')
    .update({
      flow_rate_ph_up: row.flow_rate_ph_up,
      flow_rate_ph_down: row.flow_rate_ph_down,
      relay_ph_up: row.relay_ph_up,
      relay_ph_down: row.relay_ph_down,
      updated_at: nowIso,
    })
    .eq('device_id', row.deviceId);

  if (error) {
    console.error(`[bridge] ph_flow PATCH failed (${row.deviceId}):`, error.message);
    return false;
  }
  console.log(
    `[bridge] ph_flow PATCH ph_config_view ${row.deviceId} up=${row.flow_rate_ph_up} down=${row.flow_rate_ph_down} R${row.relay_ph_up}/R${row.relay_ph_down}`
  );

  const { data: namesRow, error: namesReadError } = await supabase
    .from('relay_master')
    .select('doser_relay_names')
    .eq('device_id', row.deviceId)
    .maybeSingle();
  if (namesReadError) {
    console.error(`[bridge] ph_flow names read failed (${row.deviceId}):`, namesReadError.message);
    return true;
  }
  const doser = Array.isArray(namesRow?.doser_relay_names)
    ? [...namesRow.doser_relay_names]
    : Array(8).fill('');
  while (doser.length < 8) doser.push('');
  for (const relay of row.release || []) {
    if (relay >= 0 && relay <= 7) doser[relay] = '';
  }
  if (row.relay_ph_up != null) doser[row.relay_ph_up] = 'pH+';
  if (row.relay_ph_down != null) doser[row.relay_ph_down] = 'pH-';
  const { error: namesWriteError } = await supabase
    .from('relay_master')
    .update({ doser_relay_names: doser.slice(0, 8), updated_at: nowIso })
    .eq('device_id', row.deviceId);
  if (namesWriteError) {
    console.error(`[bridge] ph_flow names PATCH failed (${row.deviceId}):`, namesWriteError.message);
    return true;
  }
  console.log(
    `[bridge] ph_flow names ${row.deviceId} release=${(row.release || []).join(',') || '-'} up=${row.relay_ph_up} down=${row.relay_ph_down}`
  );
  return true;
}

async function handlePhFlow(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'ph_flow');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validatePhFlow(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await patchPhConfigFlow(validated.row);
}

function slaveDeviceIdFromMac(mac) {
  return `ESP32_SLAVE_${String(mac).replace(/:/g, '_')}`;
}

function validateCommandAck(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const commandId = Number(payload.id);
  const relayIndex = Number(payload.relay_index);
  const status = String(payload.status || 'completed');
  if (!Number.isInteger(commandId) || commandId <= 0) {
    return { ok: false, reason: 'id must be positive integer (relay_commands.id)' };
  }
  if (!COMMAND_ACK_STATUSES.has(status)) {
    return { ok: false, reason: `status must be one of ${[...COMMAND_ACK_STATUSES].join(', ')}` };
  }
  if (!Number.isInteger(relayIndex) || relayIndex < 0 || relayIndex > 15) {
    return { ok: false, reason: 'relay_index out of range' };
  }
  if (typeof payload.current_state !== 'boolean') {
    return { ok: false, reason: 'current_state must be boolean' };
  }

  let slaveMac = null;
  let relayStates = null;
  const macRaw = payload.slave_mac_address || payload.target_device_id;
  if (macRaw) {
    slaveMac = String(macRaw).toUpperCase();
    if (!SLAVE_MAC_RE.test(slaveMac)) {
      return { ok: false, reason: `invalid slave_mac_address: ${slaveMac}` };
    }
    if (Array.isArray(payload.relay_states)) {
      relayStates = payload.relay_states.map((v) => Boolean(v));
      if (relayStates.length < 1 || relayStates.length > 8) {
        return { ok: false, reason: 'relay_states must have 1-8 booleans' };
      }
    }
  }

  return {
    ok: true,
    row: {
      deviceId,
      commandId,
      status,
      relayIndex,
      currentState: payload.current_state,
      slaveMac,
      relayStates,
    },
  };
}

async function rpcCompleteRelayCommand(row) {
  const dedupeKey = `${row.deviceId}:${row.commandId}`;
  const lastAt = completedCommandAckIds.get(dedupeKey);
  if (lastAt && Date.now() - lastAt < 5000) {
    console.log(`[bridge] command_ack dedup ${dedupeKey}`);
    return true;
  }

  if (row.status === 'failed') {
    const { error } = await supabase
      .from('relay_commands')
      .update({
        status: 'failed',
        error_message: 'device reported failed',
        completed_at: new Date().toISOString(),
      })
      .eq('id', row.commandId)
      .eq('device_id', row.deviceId)
      .in('status', ['pending', 'sent', 'processing']);
    if (error) {
      console.error(`[bridge] command_ack FAILED id=${row.commandId}:`, error.message);
      return false;
    }
    completedCommandAckIds.set(dedupeKey, Date.now());
    console.log(
      `[bridge] command_ack FAILED id=${row.commandId} relay=${row.relayIndex} state=${row.currentState}`
    );
    return true;
  }

  const args = {
    p_command_id: row.commandId,
    p_device_id: row.deviceId,
    p_current_state: row.currentState,
  };
  if (row.slaveMac && row.relayStates) {
    args.p_slave_mac = row.slaveMac;
    args.p_relay_states = row.relayStates;
  }

  const { data, error } = await supabase.rpc('complete_relay_command', args);
  if (error) {
    console.error(`[bridge] complete_relay_command id=${row.commandId}:`, error.message);
    return false;
  }

  if (!data || data.length === 0) {
    const { data: existing, error: selErr } = await supabase
      .from('relay_commands')
      .select('id, status')
      .eq('id', row.commandId)
      .eq('device_id', row.deviceId)
      .maybeSingle();
    if (selErr) {
      console.error(`[bridge] command_ack verify id=${row.commandId}:`, selErr.message);
      return false;
    }
    if (existing?.status === 'completed') {
      completedCommandAckIds.set(dedupeKey, Date.now());
      console.log(`[bridge] command_ack id=${row.commandId} already completed`);
      return true;
    }
    console.warn(`[bridge] command_ack id=${row.commandId} RPC returned 0 rows`);
    return false;
  }

  completedCommandAckIds.set(dedupeKey, Date.now());
  console.log(
    `[bridge] RPC complete_relay_command id=${row.commandId} relay=${row.relayIndex} state=${row.currentState}`
  );
  return true;
}

function validateRuleExecuted(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const eventId = String(payload.event_id || '').trim();
  const ruleId = String(payload.rule_id || '').trim();
  const relayIndex = Number(payload.relay_index);
  const actionRaw = String(payload.action || '').toLowerCase();
  const success = payload.success !== false;

  if (!eventId || eventId.length > 128) {
    return { ok: false, reason: 'event_id required (max 128 chars)' };
  }
  if (!ruleId || ruleId.length > 128) {
    return { ok: false, reason: 'rule_id required (max 128 chars)' };
  }
  if (!Number.isInteger(relayIndex) || relayIndex < 0 || relayIndex > 15) {
    return { ok: false, reason: 'relay_index out of range' };
  }
  if (actionRaw && !RULE_EXECUTED_ACTIONS.has(actionRaw)) {
    return { ok: false, reason: `action must be one of ${[...RULE_EXECUTED_ACTIONS].join(', ')}` };
  }
  if (typeof payload.current_state !== 'boolean') {
    return { ok: false, reason: 'current_state must be boolean' };
  }

  let slaveMac = null;
  const macRaw = payload.slave_mac_address || payload.target_device_id;
  if (macRaw) {
    slaveMac = String(macRaw).toUpperCase();
    if (!SLAVE_MAC_RE.test(slaveMac)) {
      return { ok: false, reason: `invalid slave_mac_address: ${slaveMac}` };
    }
  }

  let action = actionRaw || (payload.current_state ? 'on' : 'off');
  if (action === 'toggle') {
    action = payload.current_state ? 'on' : 'off';
  }
  if (action !== 'on' && action !== 'off') {
    return { ok: false, reason: 'action must resolve to on or off' };
  }

  let durationSec = null;
  if (payload.duration_s != null) {
    const d = Number(payload.duration_s);
    if (!Number.isFinite(d) || d < 0 || d > 86400) {
      return { ok: false, reason: 'duration_s out of range' };
    }
    durationSec = Math.round(d);
  }

  return {
    ok: true,
    row: {
      deviceId,
      eventId,
      ruleId,
      relayIndex,
      action,
      currentState: payload.current_state,
      success,
      durationSec,
      slaveMac,
    },
  };
}

async function insertRuleExecutedMirror(row) {
  const dedupeKey = `${row.deviceId}:${row.eventId}`;
  const lastAt = ruleExecutedEventIds.get(dedupeKey);
  if (lastAt && Date.now() - lastAt < RULE_EXECUTED_DEDUP_MS) {
    console.log(`[bridge] rule_executed dedup ${dedupeKey}`);
    return true;
  }

  const nowIso = new Date().toISOString();
  const insertRow = {
    device_id: row.deviceId,
    relay_number: row.relayIndex,
    action: row.action,
    status: row.success ? 'completed' : 'failed',
    created_by: `decision_engine_local#${row.ruleId}`,
    completed_at: nowIso,
    current_state: row.currentState,
  };
  if (row.durationSec != null && row.durationSec > 0) {
    insertRow.duration_seconds = row.durationSec;
  }
  if (row.slaveMac) {
    insertRow.target_device_id = row.slaveMac;
  }
  if (!row.success) {
    insertRow.error_message = 'decision_engine_local actuation failed';
  }

  const { error } = await supabase.from('relay_commands').insert(insertRow);
  if (error) {
    console.error(
      `[bridge] rule_executed INSERT failed event=${row.eventId} rule=${row.ruleId}:`,
      error.message
    );
    return false;
  }

  ruleExecutedEventIds.set(dedupeKey, Date.now());
  console.log(
    `[bridge] rule_executed INSERT relay=${row.relayIndex} rule=${row.ruleId} status=${insertRow.status}`
  );
  return true;
}

function validateProcedureFinished(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const eventId = String(payload.event_id || '').trim();
  const ruleId = String(payload.rule_id || '').trim();
  const status = String(payload.status || '').trim().toLowerCase();
  const reason = payload.reason != null ? String(payload.reason).trim().slice(0, 128) : null;
  const kind = payload.kind != null ? String(payload.kind).trim().slice(0, 64) : null;

  if (!eventId || eventId.length > 128) {
    return { ok: false, reason: 'event_id required (max 128 chars)' };
  }
  if (!ruleId || ruleId.length > 128) {
    return { ok: false, reason: 'rule_id required (max 128 chars)' };
  }
  if (!PROCEDURE_FINISHED_STATUSES.has(status)) {
    return {
      ok: false,
      reason: `status must be one of ${[...PROCEDURE_FINISHED_STATUSES].join(', ')}`,
    };
  }

  return {
    ok: true,
    row: {
      deviceId,
      eventId,
      ruleId,
      status,
      reason: reason || null,
      kind: kind || null,
    },
  };
}

async function insertProcedureFinished(row) {
  const dedupeKey = `${row.deviceId}:${row.eventId}`;
  const lastAt = procedureFinishedEventIds.get(dedupeKey);
  if (lastAt && Date.now() - lastAt < PROCEDURE_FINISHED_DEDUP_MS) {
    console.log(`[bridge] procedure_finished dedup ${dedupeKey}`);
    return true;
  }

  let ruleName = null;
  {
    const { data: ruleRow } = await supabase
      .from('decision_rules')
      .select('rule_name')
      .eq('device_id', row.deviceId)
      .eq('rule_id', row.ruleId)
      .maybeSingle();
    if (ruleRow?.rule_name) {
      ruleName = String(ruleRow.rule_name).trim() || null;
    }
  }

  const insertRow = {
    device_id: row.deviceId,
    event_id: row.eventId,
    rule_id: row.ruleId,
    status: row.status,
    reason: row.reason,
    kind: row.kind,
    created_at: new Date().toISOString(),
  };
  if (ruleName) {
    insertRow.rule_name = ruleName;
  }

  let { error } = await supabase.from('procedure_events').insert(insertRow);
  // Columna rule_name aún no migrada — reintentar sin ella
  if (error && ruleName && /rule_name/i.test(error.message || '')) {
    delete insertRow.rule_name;
    ({ error } = await supabase.from('procedure_events').insert(insertRow));
  }
  if (error) {
    if (error.code === '23505') {
      procedureFinishedEventIds.set(dedupeKey, Date.now());
      console.log(`[bridge] procedure_finished unique hit ${dedupeKey}`);
      return true;
    }
    console.error(
      `[bridge] procedure_finished INSERT failed event=${row.eventId} rule=${row.ruleId}:`,
      error.message
    );
    return false;
  }

  procedureFinishedEventIds.set(dedupeKey, Date.now());
  console.log(
    `[bridge] procedure_finished INSERT rule=${row.ruleId} status=${row.status}` +
      (ruleName ? ` name=${ruleName}` : '')
  );
  return true;
}

function safeMqttRuleId(ruleId) {
  return String(ruleId).replace(/[^A-Za-z0-9._-]/g, '_').slice(0, 96);
}

function hashRuleBody(ruleBody) {
  return createHash('sha256').update(JSON.stringify(ruleBody)).digest('hex').slice(0, 16);
}

/**
 * Publica retained rules/{id} con op=disable (payload mínimo — path firmware "rules disable").
 * Usa MQTT_PUBLISH_USER/PASS (hidrowave) si existen; si no, el client del bridge.
 */
function publishRuleDisableMqtt(deviceId, ruleRow) {
  const publishUser = process.env.MQTT_PUBLISH_USER || process.env.MQTT_USER;
  const publishPass = process.env.MQTT_PUBLISH_PASS || process.env.MQTT_PASS;
  if (!publishUser || !publishPass) {
    console.warn('[bridge] auto-disable MQTT skip — sin MQTT_PUBLISH_* / MQTT_USER');
    return Promise.resolve({ ok: false, skipped: true });
  }

  // Payload mínimo: el firmware solo mira op=disable + rule_id (evita upsert enorme retained).
  const topic = `hidrowave/${deviceId}/rules/${safeMqttRuleId(ruleRow.rule_id)}`;
  const payload = JSON.stringify({
    v: 1,
    op: 'disable',
    device_id: deviceId,
    rule_id: ruleRow.rule_id,
    rule: {
      rule_id: ruleRow.rule_id,
      rule_name: ruleRow.rule_name ?? ruleRow.rule_id,
      enabled: false,
      priority: ruleRow.priority ?? 50,
    },
  });

  const publishOnce = (mqttClient) =>
    new Promise((resolve) => {
      mqttClient.publish(topic, payload, { qos: 1, retain: true }, (err) => {
        if (err) {
          console.error(`[bridge] auto-disable MQTT publish failed:`, err.message);
          resolve({ ok: false, error: err.message });
        } else {
          console.log(
            `[bridge] auto-disable MQTT published → ${topic} op=disable retained`
          );
          resolve({ ok: true });
        }
      });
    });

  /** Tres pasadas: inmediato, ~0.8s, ~3s (ventana típica de reconnect ESP). */
  const publishBurst = async (mqttClient) => {
    const r1 = await publishOnce(mqttClient);
    await new Promise((r) => setTimeout(r, 800));
    const r2 = await publishOnce(mqttClient);
    await new Promise((r) => setTimeout(r, 2200));
    const r3 = await publishOnce(mqttClient);
    return r1.ok || r2.ok || r3.ok ? { ok: true } : r3;
  };

  const useSeparateClient =
    Boolean(process.env.MQTT_PUBLISH_USER) &&
    process.env.MQTT_PUBLISH_USER !== process.env.MQTT_USER;

  const run = async () => {
    if (!useSeparateClient && client?.connected) {
      return publishBurst(client);
    }

    return new Promise((resolve) => {
      const pub = mqtt.connect(mqttUrl, {
        username: publishUser,
        password: publishPass,
        connectTimeout: 5000,
      });
      let settled = false;
      const finish = (result) => {
        if (settled) return;
        settled = true;
        setTimeout(() => {
          try {
            pub.end(true);
          } catch {
            /* ignore */
          }
        }, 300);
        resolve(result);
      };
      const timer = setTimeout(() => finish({ ok: false, error: 'timeout' }), 20000);
      pub.on('connect', async () => {
        try {
          const result = await publishBurst(pub);
          clearTimeout(timer);
          finish(result);
        } catch (e) {
          clearTimeout(timer);
          finish({ ok: false, error: e instanceof Error ? e.message : String(e) });
        }
      });
      pub.on('error', (err) => {
        clearTimeout(timer);
        console.error(`[bridge] auto-disable MQTT connect:`, err.message);
        finish({ ok: false, error: err.message });
      });
    });
  };

  return run();
}

function normalizeOwnerEmail(value) {
  if (value == null) return '';
  return String(value).trim().toLowerCase();
}

function loadOwnerEmails() {
  try {
    const parsed = JSON.parse(readFileSync(OWNER_EMAILS_PATH, 'utf8'));
    if (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) {
      return parsed;
    }
  } catch (err) {
    if (err && err.code !== 'ENOENT') {
      console.warn('[bridge] owner emails read:', err.message);
    }
  }
  return {};
}

function saveOwnerEmails(map) {
  writeFileSync(OWNER_EMAILS_PATH, JSON.stringify(map));
}

function publishRetainedEmpty(topic) {
  const publishUser = process.env.MQTT_PUBLISH_USER || process.env.MQTT_USER;
  const publishPass = process.env.MQTT_PUBLISH_PASS || process.env.MQTT_PASS;
  if (!publishUser || !publishPass) {
    console.warn('[bridge] retained clear skip — sin MQTT_PUBLISH_* / MQTT_USER');
    return Promise.resolve({ ok: false, skipped: true });
  }

  const publishOnce = (mqttClient) =>
    new Promise((resolve) => {
      mqttClient.publish(topic, '', { qos: 1, retain: true }, (err) => {
        if (err) {
          console.error(`[bridge] retained clear failed ${topic}:`, err.message);
          resolve({ ok: false, error: err.message });
        } else {
          console.log(`[bridge] retained clear → ${topic}`);
          resolve({ ok: true });
        }
      });
    });

  const useSeparateClient =
    Boolean(process.env.MQTT_PUBLISH_USER) &&
    process.env.MQTT_PUBLISH_USER !== process.env.MQTT_USER;

  if (!useSeparateClient && client?.connected) {
    return publishOnce(client);
  }

  return new Promise((resolve) => {
    const pub = mqtt.connect(mqttUrl, {
      username: publishUser,
      password: publishPass,
      connectTimeout: 5000,
    });
    let settled = false;
    const finish = (result) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      try {
        pub.end(true);
      } catch {
        /* ignore */
      }
      resolve(result);
    };
    const timer = setTimeout(() => finish({ ok: false, error: 'timeout' }), 8000);
    pub.on('connect', () => {
      publishOnce(pub).then(finish);
    });
    pub.on('error', (err) => {
      console.error(`[bridge] retained clear connect ${topic}:`, err.message);
      finish({ ok: false, error: err.message });
    });
  });
}

async function releaseDeviceRulesForNewOwner(deviceId) {
  const { data: rules, error: fetchErr } = await supabase
    .from('decision_rules')
    .select('rule_id, rule_name, priority, enabled')
    .eq('device_id', deviceId);

  if (fetchErr) {
    console.error(`[bridge] owner-change fetch decision_rules ${deviceId}:`, fetchErr.message);
    return false;
  }

  const rows = rules || [];
  const { error: updErr } = await supabase
    .from('decision_rules')
    .update({ enabled: false, updated_at: new Date().toISOString() })
    .eq('device_id', deviceId);

  if (updErr) {
    console.error(`[bridge] owner-change disable decision_rules ${deviceId}:`, updErr.message);
    return false;
  }

  for (const rule of rows) {
    const published = await publishRuleDisableMqtt(deviceId, rule);
    if (!published?.ok) {
      console.error(`[bridge] owner-change MQTT disable failed ${deviceId} ${rule.rule_id}`);
      return false;
    }
  }

  // Clear tipagem con force (Master ignora soft/empty retained tras reboot).
  const circTopic = `hidrowave/${deviceId}/circ/config`;
  const circClear = {
    v: 1,
    device_id: deviceId,
    enabled: false,
    slave_mac: '',
    relay_index: -1,
    force: true,
    op: 'clear',
  };
  const cleared = await publishMqttJson(client, circTopic, circClear, { retain: true });
  if (!cleared?.ok) {
    console.error(`[bridge] owner-change circ/config clear failed ${deviceId}`);
    return false;
  }

  console.log(`[bridge] owner-change released ${rows.length} rules ${deviceId}`);
  return true;
}

async function noteDeviceOwnerEmail(deviceId) {
  if (!deviceId || ownerReleaseInFlight.has(deviceId)) return;

  const dev = await fetchDeviceUserEmail(deviceId);
  const next = normalizeOwnerEmail(dev?.user_email);
  if (!next) return;

  const known = loadOwnerEmails();
  const prev = normalizeOwnerEmail(known[deviceId]);
  if (!prev) {
    known[deviceId] = next;
    saveOwnerEmails(known);
    console.log(`[bridge] owner email first-seen ${deviceId}`);
    return;
  }
  if (prev === next) return;

  ownerReleaseInFlight.add(deviceId);
  try {
    const ok = await releaseDeviceRulesForNewOwner(deviceId);
    if (!ok) return;
    const latest = loadOwnerEmails();
    latest[deviceId] = next;
    saveOwnerEmails(latest);
    console.log(`[bridge] owner email changed ${deviceId}`);
  } finally {
    ownerReleaseInFlight.delete(deviceId);
  }
}

/**
 * Tras procedure_finished status=completed: enabled=false en DB + MQTT disable + historial.
 * Excluye reglas fn_* (recirculación continua, etc.).
 */
async function autoDisableRuleAfterProcedure(row) {
  if (!PROCEDURE_AUTO_DISABLE) return;
  if (row.status !== 'completed') return;
  const ruleId = String(row.ruleId || '').trim();
  if (!ruleId || ruleId.toLowerCase().startsWith(PROCEDURE_AUTO_DISABLE_SKIP_PREFIX)) {
    if (ruleId) {
      console.log(`[bridge] auto-disable skip FN rule=${ruleId}`);
    }
    return;
  }

  const { data: existing, error: fetchErr } = await supabase
    .from('decision_rules')
    .select('rule_id, rule_name, rule_description, rule_json, priority, enabled')
    .eq('device_id', row.deviceId)
    .eq('rule_id', ruleId)
    .maybeSingle();

  if (fetchErr) {
    console.error(`[bridge] auto-disable fetch decision_rules:`, fetchErr.message);
    return;
  }
  if (!existing) {
    console.warn(`[bridge] auto-disable: rule not in DB rule=${ruleId}`);
    return;
  }
  // Siempre publicar MQTT disable (incluso si DB ya está false): el retained
  // upsert enabled=1 debe sobrescribirse; un early-return dejaba al ESP re-armado.
  if (existing.enabled !== false) {
    const { error: updErr } = await supabase
      .from('decision_rules')
      .update({ enabled: false, updated_at: new Date().toISOString() })
      .eq('device_id', row.deviceId)
      .eq('rule_id', ruleId);

    if (updErr) {
      console.error(`[bridge] auto-disable UPDATE failed rule=${ruleId}:`, updErr.message);
      // Aun así intentar MQTT — el retained enable es peor que DB desfasada
    } else {
      console.log(`[bridge] auto-disable DB enabled=false rule=${ruleId}`);
    }

    const { error: histErr } = await supabase.from('rule_config_events').insert({
      device_id: row.deviceId,
      rule_id: ruleId,
      rule_name: existing.rule_name ?? null,
      event_type: 'disabled',
      created_by: BRIDGE_AUTO_DISABLE_BY,
      created_at: new Date().toISOString(),
    });
    if (histErr) {
      console.warn(
        `[bridge] auto-disable rule_config_events skip:`,
        histErr.message
      );
    }
  } else {
    console.log(
      `[bridge] auto-disable DB already off — aún así MQTT disable retained rule=${ruleId}`
    );
  }

  // Regla entera y apagada. El aviso corto de op=disable pisa el texto retenido
  // y, si el chip no la tiene, no la vuelve a crear.
  existing.enabled = false;
  const published = await publishRuleUpsertMqtt(client, row.deviceId, existing);
  if (!published?.ok) {
    console.error(
      `[bridge] auto-disable full upsert failed rule=${ruleId}:`,
      published?.error || published?.skipped || 'fail'
    );
  }
}

async function handleProcedureFinished(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'procedure_finished');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateProcedureFinished(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await insertProcedureFinished(validated.row);
  await autoDisableRuleAfterProcedure(validated.row);
}

function validateRelayState(deviceId, payload) {
  if (!isValidDeviceId(deviceId)) {
    return { ok: false, reason: 'invalid device_id format' };
  }
  const idCheck = checkDeviceIdMatch(deviceId, payload);
  if (!idCheck.ok) return idCheck;

  const hasMaster = Array.isArray(payload.master) && payload.master.length > 0;
  const slaveMacRaw = payload.slave_mac_address;
  const isHeartbeat = payload.heartbeat === true;
  const hasRelayStates =
    Array.isArray(payload.relay_states) && payload.relay_states.length > 0;
  const hasSlaveLink = Boolean(slaveMacRaw) && (hasRelayStates || isHeartbeat);

  if (!hasMaster && !hasSlaveLink) {
    return { ok: false, reason: 'need master[] or slave_mac_address + (relay_states[] or heartbeat)' };
  }

  let slaveMac = null;
  let relayStates = null;
  let relayHasTimers = null;
  let relayRemainingTimes = null;

  if (slaveMacRaw) {
    slaveMac = String(slaveMacRaw).toUpperCase();
    if (!SLAVE_MAC_RE.test(slaveMac)) {
      return { ok: false, reason: `invalid slave_mac_address: ${slaveMac}` };
    }
    if (hasRelayStates) {
      relayStates = payload.relay_states.map((v) => Boolean(v));
      if (relayStates.length > 8) {
        return { ok: false, reason: 'relay_states max 8' };
      }
      if (Array.isArray(payload.relay_has_timers)) {
        relayHasTimers = payload.relay_has_timers.map((v) => Boolean(v));
      }
      if (Array.isArray(payload.relay_remaining_times)) {
        relayRemainingTimes = payload.relay_remaining_times.map((v) => Number(v) || 0);
      }
    }
  }

  return {
    ok: true,
    row: {
      deviceId,
      master: hasMaster ? payload.master.map((v) => Boolean(v)) : null,
      slaveMac,
      relayStates,
      relayHasTimers,
      relayRemainingTimes,
      linkOnline: typeof payload.link_online === 'boolean' ? payload.link_online : null,
      heartbeat: payload.heartbeat === true,
    },
  };
}

async function fetchDeviceUserEmail(deviceId) {
  const { data, error } = await supabase
    .from('device_status')
    .select('user_email, mac_address')
    .eq('device_id', deviceId)
    .maybeSingle();
  if (error) {
    console.error(`[bridge] device_status user_email ${deviceId}:`, error.message);
    return null;
  }
  return data;
}

async function patchRelaySlaveFromMqtt(row) {
  const dev = await fetchDeviceUserEmail(row.deviceId);
  if (!dev?.user_email) {
    console.warn(
      `[bridge] relay/state slave SKIP — device_status.user_email vacío para ${row.deviceId} ` +
        `(UI Atlas quedará Offline; fijar user_email en device_status)`
    );
    return false;
  }

  const slaveDeviceId = slaveDeviceIdFromMac(row.slaveMac);
  const nowIso = new Date().toISOString();
  const linkOnly = row.heartbeat && !row.relayStates;

  if (linkOnly) {
    // link_online=false: no refrescar last_update (UI se quedaría verde). 
    // last_update viejo + WS UPDATE → resolveSlaveOnline = offline al instante.
    const lastUpdate =
      row.linkOnline === false
        ? new Date(Date.now() - 3 * 60 * 1000).toISOString()
        : nowIso;
    const { error } = await supabase
      .from('relay_slaves')
      .update({ last_update: lastUpdate, updated_at: nowIso })
      .eq('device_id', slaveDeviceId);
    if (error) {
      console.error(`[bridge] relay_slaves link heartbeat ${slaveDeviceId}:`, error.message);
      return false;
    }
    console.log(
      `[bridge] PATCH relay_slaves link-only ${slaveDeviceId} via MQTT link_online=${row.linkOnline} last_update=${lastUpdate}`
    );
    return true;
  }

  const patch = {
    device_id: slaveDeviceId,
    user_email: dev.user_email,
    master_device_id: row.deviceId,
    master_mac_address: dev.mac_address || '',
    slave_mac_address: row.slaveMac,
    relay_states: row.relayStates,
    last_update: nowIso,
    updated_at: nowIso,
  };
  if (row.relayHasTimers) patch.relay_has_timers = row.relayHasTimers;
  if (row.relayRemainingTimes) patch.relay_remaining_times = row.relayRemainingTimes;
  // relay_names nunca incluido — UI es fuente de verdad; upsert solo estados/timers

  const { error } = await supabase.from('relay_slaves').upsert(patch, { onConflict: 'device_id' });
  if (error) {
    console.error(`[bridge] relay_slaves upsert ${slaveDeviceId}:`, error.message);
    return false;
  }
  console.log(`[bridge] PATCH relay_slaves ${slaveDeviceId} via MQTT`);
  return true;
}

function relayStatePatchKey(deviceId, slaveMac) {
  return `${deviceId}:${slaveMac || 'master'}`;
}

function mergeRelayStateRows(prev, next) {
  if (!prev) return next;
  return {
    deviceId: next.deviceId,
    slaveMac: next.slaveMac,
    master: next.master ?? prev.master,
    relayStates: next.relayStates ?? prev.relayStates,
    relayHasTimers: next.relayHasTimers ?? prev.relayHasTimers,
    relayRemainingTimes: next.relayRemainingTimes ?? prev.relayRemainingTimes,
    linkOnline: next.linkOnline ?? prev.linkOnline,
    heartbeat: next.heartbeat ?? prev.heartbeat,
  };
}

async function flushRelayStatePatch(key) {
  const entry = pendingRelayStatePatches.get(key);
  if (!entry) return;
  pendingRelayStatePatches.delete(key);
  clearTimeout(entry.timer);
  const ok = await patchRelaySlaveFromMqtt(entry.row);
  if (ok) {
    lastRelayStatePatchByDevice.set(key, Date.now());
  }
}

function scheduleRelayStatePatch(row) {
  const key = relayStatePatchKey(row.deviceId, row.slaveMac);
  const existing = pendingRelayStatePatches.get(key);
  if (existing?.timer) {
    clearTimeout(existing.timer);
  }
  const merged = mergeRelayStateRows(existing?.row, row);
  const timer = setTimeout(() => {
    flushRelayStatePatch(key).catch((err) => {
      console.error(`[bridge] relay/state flush ${key}:`, err.message || err);
    });
  }, relayStateCoalesceMs);
  pendingRelayStatePatches.set(key, { row: merged, timer });
}

function shouldThrottleRelayHeartbeat(deviceId, slaveMac) {
  const key = relayStatePatchKey(deviceId, slaveMac);
  const last = lastRelayHeartbeatPatchByDevice.get(key) || 0;
  if (Date.now() - last < relayHeartbeatThrottleMs) return true;
  lastRelayHeartbeatPatchByDevice.set(key, Date.now());
  return false;
}

async function handleCommandAck(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'command_ack');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateCommandAck(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await rpcCompleteRelayCommand(validated.row);
}

async function handleRuleExecuted(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'rule_executed');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateRuleExecuted(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await insertRuleExecutedMirror(validated.row);
}

async function handleRelayState(topic, message) {
  const parts = topic.split('/');
  if (parts.length !== 4 || parts[0] !== 'hidrowave' || parts[2] !== 'relay' || parts[3] !== 'state') {
    return;
  }
  const deviceId = parts[1];

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateRelayState(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  if (validated.row.slaveMac) {
    const gapKey = relayStatePatchKey(deviceId, validated.row.slaveMac);
    const last = lastRelayStatePatchByDevice.get(gapKey) || 0;
    if (last > 0 && Date.now() - last > 90000) {
      console.log(
        `[bridge] slave_link_gap device=${deviceId} mac=${validated.row.slaveMac} gap_s=${Math.round((Date.now() - last) / 1000)}`
      );
    }
  }

  if (validated.row.slaveMac) {
    const linkOnly = validated.row.heartbeat && !validated.row.relayStates;
    if (linkOnly) {
      if (shouldThrottleRelayHeartbeat(deviceId, validated.row.slaveMac)) {
        console.log(`[bridge] Throttled relay/state link heartbeat ${deviceId}`);
        return;
      }
      await patchRelaySlaveFromMqtt(validated.row);
      lastRelayStatePatchByDevice.set(
        relayStatePatchKey(deviceId, validated.row.slaveMac),
        Date.now()
      );
      return;
    }
    if (validated.row.relayStates) {
      scheduleRelayStatePatch(validated.row);
    }
  }
}

async function handleStatus(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'status');
  if (!deviceId) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }

  const validated = validateStatus(deviceId, payload);
  if (!validated.ok) {
    console.warn(`[bridge] Rejected ${topic}: ${validated.reason}`);
    return;
  }

  await patchOnline(deviceId, validated.online);
}

async function markStaleDevicesOffline() {
  const now = Date.now();
  for (const [deviceId, lastAt] of lastHeartbeatAtByDevice.entries()) {
    if (now - lastAt >= heartbeatStaleMs) {
      console.warn(`[bridge] Stale heartbeat ${deviceId} â€” marking offline`);
      await patchOnline(deviceId, false);
    }
  }
}

const client = mqtt.connect(mqttUrl, {
  username: process.env.MQTT_USER,
  password: process.env.MQTT_PASS,
  reconnectPeriod: 5000,
  connectTimeout: 30000,
});

client.on('connect', () => {
  console.log(`[bridge] Connected to ${mqttUrl}`);
  subscribedAt = Date.now();
  client.subscribe(TOPICS, { qos: 0 }, (err) => {
    if (err) {
      console.error('[bridge] Subscribe failed:', err.message);
      process.exit(1);
    }
    console.log(
      `[bridge] Subscribed ${TOPICS.join(', ')} | telemetry ${telemetryThrottleMs}ms | levels ${levelsEventThrottleMs}ms | heartbeat ${heartbeatThrottleMs}ms | ec_operation ${ecOperationThrottleMs}ms | ph_operation ${phOperationThrottleMs}ms | stale ${heartbeatStaleMs}ms | retain-grace ${RETAIN_SUBSCRIBE_GRACE_MS}ms`
    );
  });
});

// Web reset / UPDATE pump_quantity → republish retained (paridad HMI)
startPumpQuantityRealtime();

async function publishRelayCatalogs() {
  for (const deviceId of catalogDevices) {
    const { data, error } = await supabase
      .from('relay_slaves')
      .select('device_id, slave_mac_address, relay_names')
      .eq('master_device_id', deviceId);
    if (error) {
      console.error(`[bridge] relay_names ${deviceId}:`, error.message);
      continue;
    }
    const rows = (data || []).filter((row) =>
      SLAVE_MAC_RE.test(String(row.slave_mac_address || ''))
    );
    const nameById = new Map();
    const ids = [...new Set(rows.map((row) => row.device_id).filter(Boolean))];
    if (ids.length > 0) {
      const named = await supabase
        .from('device_status')
        .select('device_id, device_name')
        .in('device_id', ids);
      if (named.error) {
        console.error(`[bridge] relay_names place ${deviceId}:`, named.error.message);
      } else {
        for (const row of named.data || []) {
          nameById.set(row.device_id, typeof row.device_name === 'string' ? row.device_name : '');
        }
      }
    }
    const slaves = rows.map((row) => ({
      mac: String(row.slave_mac_address),
      place: nameById.get(row.device_id) || '',
      names: Array.isArray(row.relay_names)
        ? row.relay_names.slice(0, 8).map((name) => (typeof name === 'string' ? name : ''))
        : [],
    }));
    const body = { v: 1, op: 'relay_names', device_id: deviceId, slaves };
    const text = JSON.stringify(body);
    const prev = catalogPublished.get(deviceId);
    if (prev && prev.text === text && Date.now() - prev.at < 10 * 60 * 1000) {
      continue;
    }
    const topic = `hidrowave/${deviceId}/rules/__relay_names`;
    const published = await publishMqttJson(client, topic, body, { retain: true });
    if (published.ok) {
      catalogPublished.set(deviceId, { text, at: Date.now() });
      const places = slaves.map((slave) => slave.place || '-').join(',');
      console.log(`[bridge] relay_names ${deviceId} slaves=${slaves.length} place=${places}`);
    } else {
      console.error(`[bridge] relay_names publish ${deviceId}:`, published.error || published.skipped);
    }
  }
}

function macKey(mac) {
  return String(mac || '').trim().toUpperCase();
}

/** Reglas fn de recirculação — espejo de tipagem P1 en relay_master.hydraulic_roles_json */
const CIRC_FN_RULE_IDS = new Set(['fn_recirculacao_continua', 'fn_circulation']);

function isCircFnRuleId(ruleId) {
  return CIRC_FN_RULE_IDS.has(String(ruleId || '').trim());
}

function parseDeviceIdFromCircConfigTopic(topic) {
  const parts = String(topic || '').split('/');
  if (
    parts.length !== 4 ||
    parts[0] !== 'hidrowave' ||
    parts[2] !== 'circ' ||
    parts[3] !== 'config'
  ) {
    return null;
  }
  return parts[1];
}

function extractCircBindingFromRuleJson(ruleJson) {
  if (!ruleJson || typeof ruleJson !== 'object') return null;
  const actions = Array.isArray(ruleJson.actions) ? ruleJson.actions : [];
  for (const action of actions) {
    if (!action || typeof action !== 'object') continue;
    const mac = macKey(action.target_device_id || action.slave_mac || action.slaveMac || '');
    const relay = Number(action.target_relay ?? action.relay_index ?? action.relayIndex);
    if (SLAVE_MAC_RE.test(mac) && Number.isInteger(relay) && relay >= 0 && relay <= 7) {
      return { slaveMac: mac, relayIndex: relay };
    }
  }
  return null;
}

/**
 * Espejo tipagem Core/HMI → UI web (Automação lee hydraulic_roles_json).
 * binding=null → quita circulation_pump; no toca otras roles.
 */
async function syncHydraulicCirculationRole(deviceId, binding) {
  if (!deviceId || !isValidDeviceId(deviceId)) return;

  const { data, error } = await supabase
    .from('relay_master')
    .select('device_id, hydraulic_roles_json, user_email')
    .eq('device_id', deviceId)
    .maybeSingle();
  if (error) {
    console.error(`[bridge] hydraulic_roles fetch ${deviceId}:`, error.message);
    return;
  }

  const roles =
    data?.hydraulic_roles_json && typeof data.hydraulic_roles_json === 'object'
      ? { ...data.hydraulic_roles_json }
      : {};

  if (binding?.slaveMac && Number.isInteger(binding.relayIndex)) {
    roles.circulation_pump = {
      target: 'slave',
      slaveMac: binding.slaveMac,
      relayIndex: binding.relayIndex,
    };
  } else {
    delete roles.circulation_pump;
  }

  const payload = {
    device_id: deviceId,
    hydraulic_roles_json: roles,
    updated_at: new Date().toISOString(),
  };

  if (data?.device_id) {
    const { error: updErr } = await supabase
      .from('relay_master')
      .update(payload)
      .eq('device_id', deviceId);
    if (updErr) {
      console.error(`[bridge] hydraulic_roles patch ${deviceId}:`, updErr.message);
      return;
    }
  } else {
    const { error: insErr } = await supabase.from('relay_master').insert({
      ...payload,
      user_email: 'system@hydrowave.local',
    });
    if (insErr) {
      console.error(`[bridge] hydraulic_roles insert ${deviceId}:`, insErr.message);
      return;
    }
  }

  console.log(
    `[bridge] hydraulic_roles ${deviceId} circulation_pump=${
      binding ? `${binding.slaveMac} R${binding.relayIndex}` : 'cleared'
    }`
  );
}

async function handleCircConfig(topic, message) {
  const deviceId = parseDeviceIdFromCircConfigTopic(topic);
  if (!deviceId || !isValidDeviceId(deviceId)) return;

  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.warn(`[bridge] Invalid JSON on ${topic}`);
    return;
  }
  if (payload.device_id && String(payload.device_id) !== deviceId) {
    console.warn(`[bridge] Rejected ${topic}: device_id mismatch`);
    return;
  }

  const enabled = payload.enabled === true || payload.enabled === 1 || payload.enabled === '1';
  const forceClear =
    payload.force === true ||
    payload.force === 1 ||
    String(payload.op || '').trim() === 'clear';
  const mac = macKey(payload.slave_mac || payload.slaveMac || '');
  const relay = Number(payload.relay_index ?? payload.relayIndex);

  if (enabled && SLAVE_MAC_RE.test(mac) && Number.isInteger(relay) && relay >= 0 && relay <= 7) {
    await syncHydraulicCirculationRole(deviceId, { slaveMac: mac, relayIndex: relay });
    return;
  }

  // Misma política que el Master: soft clear sin force no borra tipagem cloud.
  if (!forceClear) {
    console.log(`[bridge] circ/config soft clear ignored for hydraulic_roles ${deviceId}`);
    return;
  }

  await syncHydraulicCirculationRole(deviceId, null);
}

async function handleHmiRelayName(deviceId, payload) {
  const mac = macKey(payload.mac);
  const relay = Number(payload.relay);
  const name = String(payload.name || '')
    .replace(/[\u0000-\u001f]/g, '')
    .trim()
    .slice(0, 31);
  if (!SLAVE_MAC_RE.test(mac) || !Number.isInteger(relay) || relay < 0 || relay > 7) {
    console.error(`[bridge] hmi_rule_set relay_name inválido ${deviceId}`);
    return;
  }
  const { data, error } = await supabase
    .from('relay_slaves')
    .select('device_id, slave_mac_address, relay_names')
    .eq('master_device_id', deviceId);
  if (error) {
    console.error(`[bridge] hmi_rule_set relay_name ${deviceId}:`, error.message);
    return;
  }
  const row = (data || []).find((item) => macKey(item.slave_mac_address) === mac);
  if (!row) {
    console.error(`[bridge] hmi_rule_set relay_name sin slave ${mac}`);
    return;
  }
  const names = Array.isArray(row.relay_names)
    ? row.relay_names.slice(0, 8).map((item) => (typeof item === 'string' ? item : ''))
    : [];
  while (names.length < 8) {
    names.push('');
  }
  names[relay] = name;
  const { error: updErr } = await supabase
    .from('relay_slaves')
    .update({ relay_names: names, updated_at: new Date().toISOString() })
    .eq('device_id', row.device_id);
  if (updErr) {
    console.error(`[bridge] hmi_rule_set relay_name ${mac} R${relay}:`, updErr.message);
    return;
  }
  catalogPublished.delete(deviceId);
  await publishRelayCatalogs();
  console.log(`[bridge] hmi_rule_set relay_name ${deviceId} ${mac} R${relay} "${name}"`);
}

async function handleHmiRuleSet(topic, message) {
  const deviceId = parseDeviceIdFromTopic(topic, 'hmi_rule_set');
  if (!deviceId || !isValidDeviceId(deviceId)) {
    return;
  }
  let payload;
  try {
    payload = JSON.parse(message.toString());
  } catch {
    console.error('[bridge] hmi_rule_set JSON inválido');
    return;
  }
  if (String(payload.op || '') === 'relay_name') {
    await handleHmiRelayName(deviceId, payload);
    return;
  }
  const ruleId = String(payload.rule_id || '').trim();
  if (!ruleId) {
    return;
  }
  const op = String(payload.op || '').trim();
  if (op === 'delete') {
    const { error: delErr } = await supabase
      .from('decision_rules')
      .delete()
      .eq('device_id', deviceId)
      .eq('rule_id', ruleId);
    if (delErr) {
      console.error(`[bridge] hmi_rule_set delete ${ruleId}:`, delErr.message);
      return;
    }
    const topicOut = `hidrowave/${deviceId}/rules/${safeMqttRuleId(ruleId)}`;
    const published = await publishMqttJson(
      client,
      topicOut,
      { v: 1, op: 'delete', device_id: deviceId, rule_id: ruleId },
      { retain: true }
    );
    if (isCircFnRuleId(ruleId)) {
      await syncHydraulicCirculationRole(deviceId, null);
    }
    console.log(`[bridge] hmi_rule_set delete ${deviceId} ${ruleId} mqtt=${published.ok}`);
    return;
  }
  if (op === 'create') {
    const ruleJson = payload.rule_json;
    if (!ruleJson || typeof ruleJson !== 'object') {
      console.error(`[bridge] hmi_rule_set create ${ruleId}: sin rule_json`);
      return;
    }
    const row = {
      device_id: deviceId,
      rule_id: ruleId,
      rule_name: String(payload.rule_name || ruleId).slice(0, 80),
      rule_description: String(payload.rule_description || 'Creada en el HMI'),
      rule_json: ruleJson,
      enabled:
        payload.enabled === true ||
        payload.enabled === 1 ||
        payload.enabled === '1',
      priority: Number.isFinite(Number(payload.priority)) ? Number(payload.priority) : 40,
      updated_at: new Date().toISOString(),
      created_by: 'hmi',
    };
    const { data: existing, error: existErr } = await supabase
      .from('decision_rules')
      .select('rule_id')
      .eq('device_id', deviceId)
      .eq('rule_id', ruleId)
      .maybeSingle();
    if (existErr) {
      console.error(`[bridge] hmi_rule_set create lookup ${ruleId}:`, existErr.message);
      return;
    }
    const write = existing
      ? await supabase.from('decision_rules').update(row).eq('device_id', deviceId).eq('rule_id', ruleId)
      : await supabase.from('decision_rules').insert(row);
    if (write.error) {
      console.error(`[bridge] hmi_rule_set create ${ruleId}:`, write.error.message);
      return;
    }
    const published = await publishRuleUpsertMqtt(client, deviceId, row);
    if (isCircFnRuleId(ruleId)) {
      const binding = extractCircBindingFromRuleJson(ruleJson);
      if (binding) {
        await syncHydraulicCirculationRole(deviceId, binding);
      }
    }
    console.log(`[bridge] hmi_rule_set create ${deviceId} ${ruleId} mqtt=${published.ok}`);
    return;
  }
  const enabled = payload.enabled === true || payload.enabled === 1 || payload.enabled === '1';
  const { error: updErr } = await supabase
    .from('decision_rules')
    .update({ enabled })
    .eq('device_id', deviceId)
    .eq('rule_id', ruleId);
  if (updErr) {
    console.error(`[bridge] hmi_rule_set update ${ruleId}:`, updErr.message);
    return;
  }
  if (!enabled) {
    await publishRuleDisableMqtt(deviceId, { rule_id: ruleId, rule_name: ruleId, priority: 50 });
    console.log(`[bridge] hmi_rule_set disable ${deviceId} ${ruleId}`);
    return;
  }
  const { data: row, error: fetchErr } = await supabase
    .from('decision_rules')
    .select('rule_id, rule_name, rule_description, rule_json, enabled, priority')
    .eq('device_id', deviceId)
    .eq('rule_id', ruleId)
    .maybeSingle();
  if (fetchErr || !row) {
    console.error(`[bridge] hmi_rule_set fetch ${ruleId}:`, fetchErr?.message || 'ausente');
    return;
  }
  row.enabled = true;
  const published = await publishRuleUpsertMqtt(client, deviceId, row);
  console.log(`[bridge] hmi_rule_set enable ${deviceId} ${ruleId} mqtt=${published.ok}`);
}

client.on('message', (topic, message, packet) => {
  if (packet && packet.retain && subscribedAt > 0 && Date.now() - subscribedAt < RETAIN_SUBSCRIBE_GRACE_MS) {
    console.log(`[bridge] ignore retained on subscribe ${topic}`);
    return;
  }
  const suffix = topicSuffix(topic);
  const run = async () => {
    if (suffix === 'telemetry') {
      await handleTelemetry(topic, message);
    } else if (suffix === 'levels') {
      await handleLevels(topic, message);
    } else if (suffix === 'heartbeat') {
      await handleHeartbeat(topic, message);
    } else if (suffix === 'status') {
      await handleStatus(topic, message);
    } else if (suffix === 'ec_operation') {
      await handleEcOperation(topic, message);
    } else if (suffix === 'dose') {
      await handleDose(topic, message);
    } else if (suffix === 'ph_operation') {
      await handlePhOperation(topic, message);
    } else if (suffix === 'ph_dose') {
      await handlePhDose(topic, message);
    } else if (suffix === 'ec_metric') {
      await handleEcMetric(topic, message);
    } else if (suffix === 'ph_metric') {
      await handlePhMetric(topic, message);
    } else if (suffix === 'ec_gain') {
      await handleEcGain(topic, message);
    } else if (suffix === 'ec_nutrients') {
      await handleEcNutrients(topic, message);
    } else if (suffix === 'ph_gain') {
      await handlePhGain(topic, message);
    } else if (suffix === 'auto_switch') {
      await handleAutoSwitch(topic, message);
    } else if (suffix === 'hmi_loop') {
      await handleHmiLoop(topic, message);
    } else if (suffix === 'ph_flow') {
      await handlePhFlow(topic, message);
    } else if (suffix === 'ph_ml') {
      await handlePhMl(topic, message);
    } else if (suffix === 'ec_dilution') {
      await handleEcDilution(topic, message);
    } else if (suffix === 'command_ack') {
      await handleCommandAck(topic, message);
    } else if (suffix === 'rule_executed') {
      await handleRuleExecuted(topic, message);
    } else if (suffix === 'procedure_finished') {
      await handleProcedureFinished(topic, message);
    } else if (topic.endsWith('/relay/state')) {
      await handleRelayState(topic, message);
    } else if (suffix === 'hmi_rule_set') {
      await handleHmiRuleSet(topic, message);
    } else if (topic.endsWith('/circ/config')) {
      await handleCircConfig(topic, message);
    }
  };
  run().catch((e) => {
    console.error('[bridge] Handler error:', e.message);
  });
});

client.on('error', (err) => {
  console.error('[bridge] MQTT error:', err.message);
});

setInterval(() => {
  markStaleDevicesOffline().catch((e) => {
    console.error('[bridge] Stale check error:', e.message);
  });
}, Math.min(heartbeatStaleMs, 60000));

setInterval(() => {
  publishRelayCatalogs().catch((e) => {
    console.error('[bridge] relay_names error:', e.message);
  });
}, 20000);

// Scheduler — avalia rule_schedules a cada 60s
setInterval(() => {
  evaluateSchedules(supabase, client).catch((e) => {
    console.error('[bridge] scheduler error:', e.message);
  });
}, 60_000);

process.on('SIGINT', () => {
  client.end(true, () => process.exit(0));
});
