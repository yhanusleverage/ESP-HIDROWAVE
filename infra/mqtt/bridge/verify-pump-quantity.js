/**
 * Bancada: increment idempotente en Supabase + publish MQTT retained.
 * Uso: node verify-pump-quantity.js [device_id] [relay]
 *
 * Sin el publish MQTT, solo se prueba la tabla (web OK, HMI no).
 */
import 'dotenv/config';
import ws from 'ws';
import mqtt from 'mqtt';
import { createClient } from '@supabase/supabase-js';

const url = process.env.SUPABASE_URL;
const key = process.env.SUPABASE_SERVICE_ROLE_KEY || process.env.SUPABASE_KEY;
const deviceId = process.argv[2] || process.env.VERIFY_DEVICE_ID || 'ESP32_HIDRO_1A575C';
const relay = Number(process.argv[3] ?? 0);
const seq = `bench-qty-${Date.now()}`;
const seq2 = `${seq}-b`;

const mqttHost = process.env.MQTT_HOST || '127.0.0.1';
const mqttPort = process.env.MQTT_PORT || '1883';
// pump_quantity write está en bridge_internal (y debe estar también en
 // MQTT_PUBLISH_USER/hidrowave). Preferir bridge_internal para este topic.
const mqttUser = process.env.MQTT_USER || process.env.MQTT_PUBLISH_USER;
const mqttPass = process.env.MQTT_PASS || process.env.MQTT_PUBLISH_PASS;

if (!url || !key) {
  console.error('Missing SUPABASE_URL / SUPABASE_SERVICE_ROLE_KEY');
  process.exit(1);
}

const supabase = createClient(url, key, {
  auth: { persistSession: false, autoRefreshToken: false },
  realtime: { transport: ws },
});

async function publishSnapshot() {
  if (!mqttUser || !mqttPass) {
    return { ok: false, error: 'sin MQTT_USER/MQTT_PASS' };
  }

  const { data, error } = await supabase
    .from('pump_quantity')
    .select('relay_index, total_ml, role')
    .eq('device_id', deviceId)
    .order('relay_index', { ascending: true });
  if (error) return { ok: false, error: error.message };

  const pumps = (data || []).map((row) => ({
    relay: Number(row.relay_index),
    totalMl: Number(row.total_ml) || 0,
    role: typeof row.role === 'string' ? row.role : 'other',
  }));
  const body = { v: 1, device_id: deviceId, pumps };
  const topic = `hidrowave/${deviceId}/pump_quantity`;
  const payload = JSON.stringify(body);

  return new Promise((resolve) => {
    const client = mqtt.connect(`mqtt://${mqttHost}:${mqttPort}`, {
      username: mqttUser,
      password: mqttPass,
      connectTimeout: 8000,
    });
    const timer = setTimeout(() => {
      try {
        client.end(true);
      } catch {
        /* ignore */
      }
      resolve({ ok: false, error: 'mqtt timeout' });
    }, 10000);

    client.on('error', (err) => {
      clearTimeout(timer);
      try {
        client.end(true);
      } catch {
        /* ignore */
      }
      resolve({ ok: false, error: err.message });
    });

    client.on('connect', () => {
      client.publish(topic, payload, { qos: 1, retain: true }, (err) => {
        clearTimeout(timer);
        setTimeout(() => {
          try {
            client.end(true);
          } catch {
            /* ignore */
          }
        }, 200);
        if (err) resolve({ ok: false, error: err.message });
        else {
          console.log(
            `[mqtt] published ${topic} pumps=${pumps.length} ` +
              pumps.map((p) => `r${p.relay}=${p.totalMl}`).join(' ')
          );
          resolve({ ok: true, pumps });
        }
      });
    });
  });
}

async function main() {
  const { data: inc1, error: e1 } = await supabase.rpc('increment_pump_quantity', {
    p_device_id: deviceId,
    p_relay_index: relay,
    p_ml: 2.5,
    p_sequence_id: seq,
    p_role: 'ec',
  });
  if (e1) throw e1;
  const after1 = Number(inc1?.total_ml);
  console.log(`[1] after first increment total_ml=${after1} seq=${seq}`);
  if (!(after1 >= 2.5 - 0.001)) {
    throw new Error('FAIL: total did not include 2.5');
  }

  const { data: inc2, error: e2 } = await supabase.rpc('increment_pump_quantity', {
    p_device_id: deviceId,
    p_relay_index: relay,
    p_ml: 2.5,
    p_sequence_id: seq,
    p_role: 'ec',
  });
  if (e2) throw e2;
  const after2 = Number(inc2?.total_ml);
  console.log(`[2] after replay total_ml=${after2}`);
  if (Math.abs(after2 - after1) > 0.001) {
    throw new Error('FAIL: replay duplicated ml');
  }

  const { data: inc3, error: e3 } = await supabase.rpc('increment_pump_quantity', {
    p_device_id: deviceId,
    p_relay_index: relay,
    p_ml: 1.0,
    p_sequence_id: seq2,
    p_role: 'ec',
  });
  if (e3) throw e3;
  const after3 = Number(inc3?.total_ml);
  console.log(`[3] after new seq +1ml total_ml=${after3}`);
  if (Math.abs(after3 - (after1 + 1.0)) > 0.001) {
    throw new Error('FAIL: second sequence did not add 1ml');
  }

  console.log('OK pump_quantity bench (increment + idempotency)');

  const pub = await publishSnapshot();
  if (!pub.ok) {
    console.error('FAIL mqtt publish:', pub.error);
    console.error(
      '→ Supabase OK (web), pero sin MQTT el Master/HMI no reciben total_ml'
    );
    process.exit(2);
  }
  console.log('OK mqtt pump_quantity retained published');
  console.log(
    'Ahora: mosquitto_sub debe ver JSON; Master serial: rx .../pump_quantity → HMI'
  );
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
