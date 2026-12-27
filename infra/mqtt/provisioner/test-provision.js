import { mkdtempSync, readFileSync, writeFileSync } from 'fs';
import { tmpdir } from 'os';
import { join } from 'path';
import { provisionDevice } from './provision.js';

function assert(cond, msg) {
  if (!cond) throw new Error(msg);
}

const dir = mkdtempSync(join(tmpdir(), 'mqtt-prov-'));
const aclFile = join(dir, 'acl');
const passwdFile = join(dir, 'passwd');

writeFileSync(
  aclFile,
  [
    'user bridge_internal',
    'topic read hidrowave/+/telemetry',
    '',
    'user hidrowave',
    'topic write hidrowave/+/command',
    '',
    '# --- device ESP32_HIDRO_1A575C (align-broker-production.sh) ---',
    'user mqtt_ESP32_HIDRO_1A575C',
    'topic read hidrowave/ESP32_HIDRO_1A575C/command',
    'topic write hidrowave/ESP32_HIDRO_1A575C/#',
    '',
  ].join('\n'),
  'utf8'
);
writeFileSync(passwdFile, 'mqtt_ESP32_HIDRO_1A575C:old\n', 'utf8');

const first = provisionDevice({
  deviceId: 'ESP32_HIDRO_1A575C',
  mqttPass: 'bench-pass',
  aclFile,
  passwdFile,
  dryRun: true,
});
assert(first.ok === true, 'primer provision banco debe ser ok');
assert(first.acl_added === false, 'banco ya tenia ACL: no duplicar');
assert(first.already_existed === true, 'banco ya existia');
assert(first.acl_user_blocks === 1, 'un solo bloque ACL del banco');
assert(first.acl_patched === true, 'banco incompleto debe completar reads faltantes');

const second = provisionDevice({
  deviceId: 'ESP32_HIDRO_1A575C',
  mqttPass: 'bench-pass',
  aclFile,
  passwdFile,
  dryRun: true,
});
assert(second.acl_added === false, 'segundo provision sigue idempotente');
assert(second.acl_patched === false, 'segundo provision no vuelve a parchear');
assert(second.acl_user_blocks === 1, 'sigue un solo bloque');

const created = provisionDevice({
  deviceId: 'ESP32_HIDRO_ABCDEF',
  mqttPass: 'new-master-pass',
  aclFile,
  passwdFile,
  dryRun: true,
});
assert(created.acl_added === true, 'master nuevo debe agregar ACL');
assert(created.created === true, 'master nuevo created');

const acl = readFileSync(aclFile, 'utf8');
assert(acl.includes('user bridge_internal'), 'no tocar bridge_internal');
assert(acl.includes('user hidrowave'), 'no tocar hidrowave');
assert(acl.includes('user mqtt_ESP32_HIDRO_1A575C'), 'conservar banco');
assert(acl.includes('user mqtt_ESP32_HIDRO_ABCDEF'), 'agregar master nuevo');
assert(
  (acl.match(/^user mqtt_ESP32_HIDRO_1A575C$/gm) || []).length === 1,
  'banco sin bloque duplicado'
);
assert(acl.includes('topic read hidrowave/ESP32_HIDRO_ABCDEF/pump_quantity'), 'ACL pump_quantity');

let rejected = false;
try {
  provisionDevice({
    deviceId: 'SLAVE_BAD',
    mqttPass: ' bench-pass',
    aclFile,
    passwdFile,
    dryRun: true,
  });
} catch (error) {
  rejected = error.status === 400;
}
assert(rejected, 'device_id invalido debe fallar');

console.log('provisioner tests ok');
console.log(`tmp=${dir}`);
