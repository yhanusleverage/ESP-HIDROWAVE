import { execFileSync } from 'child_process';
import {
  chmodSync,
  existsSync,
  mkdirSync,
  readFileSync,
  writeFileSync,
} from 'fs';
import { dirname } from 'path';

export const DEVICE_ID_RE = /^ESP32_HIDRO_[0-9A-F]{6}$/;

export function mqttUserFor(deviceId) {
  return `mqtt_${deviceId}`;
}

export function aclMarkerFor(deviceId) {
  return `# --- device ${deviceId} (mqtt-provisioner) ---`;
}

export function aclBlockFor(deviceId) {
  const user = mqttUserFor(deviceId);
  return [
    '',
    aclMarkerFor(deviceId),
    `user ${user}`,
    `topic read hidrowave/${deviceId}/command`,
    `topic read hidrowave/${deviceId}/ec/config`,
    `topic read hidrowave/${deviceId}/ph/config`,
    `topic read hidrowave/${deviceId}/circ/config`,
    `topic read hidrowave/${deviceId}/rules/#`,
    `topic read hidrowave/${deviceId}/procedure/cmd`,
    `topic read hidrowave/${deviceId}/pump_quantity`,
    `topic write hidrowave/${deviceId}/#`,
    '',
  ].join('\n');
}

function ensureParent(filePath) {
  const dir = dirname(filePath);
  if (dir && dir !== '.' && !existsSync(dir)) {
    mkdirSync(dir, { recursive: true });
  }
}

function readText(filePath) {
  if (!existsSync(filePath)) return '';
  return readFileSync(filePath, 'utf8');
}

function requiredReadTopics(deviceId) {
  return [
    `topic read hidrowave/${deviceId}/command`,
    `topic read hidrowave/${deviceId}/ec/config`,
    `topic read hidrowave/${deviceId}/ph/config`,
    `topic read hidrowave/${deviceId}/circ/config`,
    `topic read hidrowave/${deviceId}/rules/#`,
    `topic read hidrowave/${deviceId}/procedure/cmd`,
    `topic read hidrowave/${deviceId}/pump_quantity`,
  ];
}

function aclHasUser(aclText, deviceId) {
  const user = mqttUserFor(deviceId);
  return new RegExp(`^user ${user}\\s*$`, 'm').test(aclText);
}

function aclHasDevice(aclText, deviceId) {
  const writeLine = `topic write hidrowave/${deviceId}/#`;
  return aclHasUser(aclText, deviceId) && aclText.includes(writeLine);
}

/** Si el user ya existe, no crea otro bloque: solo añade reads que falten. */
function ensureExistingAclReads(aclText, deviceId) {
  const missing = requiredReadTopics(deviceId).filter((line) => !aclText.includes(line));
  const writeLine = `topic write hidrowave/${deviceId}/#`;
  const needsWrite = !aclText.includes(writeLine);
  if (missing.length === 0 && !needsWrite) {
    return { text: aclText, patched: false };
  }

  const user = mqttUserFor(deviceId);
  const lines = aclText.split(/\r?\n/);
  const userIdx = lines.findIndex((line) => line.trim() === `user ${user}`);
  if (userIdx < 0) {
    return { text: aclText, patched: false };
  }

  let insertAt = userIdx + 1;
  while (insertAt < lines.length) {
    const trimmed = lines[insertAt].trim();
    if (trimmed.startsWith('user ') || trimmed.startsWith('# --- device ')) break;
    insertAt += 1;
  }

  const extra = [...missing];
  if (needsWrite) extra.push(writeLine);
  lines.splice(insertAt, 0, ...extra);
  return { text: lines.join('\n'), patched: true };
}

function passwdHasUser(passwdText, user) {
  return passwdText.split(/\r?\n/).some((line) => line.startsWith(`${user}:`));
}

function writePasswdDry(passwdFile, user, password) {
  ensureParent(passwdFile);
  const current = readText(passwdFile);
  const lines = current
    .split(/\r?\n/)
    .filter((line) => line && !line.startsWith(`${user}:`));
  lines.push(`${user}:dry-run`);
  writeFileSync(passwdFile, `${lines.join('\n')}\n`, { encoding: 'utf8', mode: 0o640 });
  void password;
}

function upsertPasswdLive(passwdFile, user, password) {
  execFileSync('mosquitto_passwd', ['-b', passwdFile, user, password], {
    stdio: ['ignore', 'pipe', 'pipe'],
  });
}

function reloadMosquitto() {
  try {
    execFileSync('systemctl', ['reload', 'mosquitto'], { stdio: 'ignore' });
  } catch {
    execFileSync('systemctl', ['restart', 'mosquitto'], { stdio: 'ignore' });
  }
}

function fixPerms(aclFile, passwdFile) {
  try {
    execFileSync('chown', ['mosquitto:mosquitto', aclFile, passwdFile], {
      stdio: 'ignore',
    });
  } catch {
    // DRY_RUN o entorno local sin usuario mosquitto
  }
  try {
    chmodSync(aclFile, 0o640);
    chmodSync(passwdFile, 0o640);
  } catch {
    // Windows
  }
}

/**
 * Alta idempotente: no reescribe ACL base ni retira otros Masters.
 * Si el user/ACL ya existe (banco actual), solo actualiza la clave.
 */
export function provisionDevice({
  deviceId,
  mqttPass,
  aclFile,
  passwdFile,
  dryRun = false,
}) {
  deviceId = String(deviceId || '').trim().toUpperCase();
  if (!DEVICE_ID_RE.test(deviceId)) {
    const err = new Error('device_id invalido');
    err.status = 400;
    throw err;
  }
  if (!mqttPass || String(mqttPass).length < 6) {
    const err = new Error('mqtt_pass invalido');
    err.status = 400;
    throw err;
  }

  const user = mqttUserFor(deviceId);
  ensureParent(aclFile);
  ensureParent(passwdFile);
  if (!existsSync(aclFile)) writeFileSync(aclFile, '', 'utf8');
  if (!existsSync(passwdFile)) writeFileSync(passwdFile, '', 'utf8');

  const aclBefore = readText(aclFile);
  const passwdBefore = readText(passwdFile);
  const alreadyAcl = aclHasDevice(aclBefore, deviceId);
  const alreadyUser = passwdHasUser(passwdBefore, user);
  const alreadyAclUser = aclHasUser(aclBefore, deviceId);

  if (dryRun) {
    writePasswdDry(passwdFile, user, mqttPass);
  } else {
    upsertPasswdLive(passwdFile, user, mqttPass);
  }

  let aclAdded = false;
  let aclPatched = false;
  if (!alreadyAclUser) {
    const nextAcl = `${aclBefore.replace(/\s*$/, '')}${aclBlockFor(deviceId)}`;
    writeFileSync(aclFile, nextAcl, 'utf8');
    aclAdded = true;
  } else if (!alreadyAcl || requiredReadTopics(deviceId).some((line) => !aclBefore.includes(line))) {
    const ensured = ensureExistingAclReads(aclBefore, deviceId);
    if (ensured.patched) {
      writeFileSync(aclFile, ensured.text, 'utf8');
      aclPatched = true;
    }
  }

  fixPerms(aclFile, passwdFile);

  if (!dryRun) {
    reloadMosquitto();
  }

  const aclAfter = readText(aclFile);
  const blockCount = aclAfter
    .split(/\r?\n/)
    .filter((line) => line.trim() === `user ${user}`).length;

  return {
    ok: true,
    device_id: deviceId,
    mqtt_user: user,
    created: !(alreadyAcl && alreadyUser),
    already_existed: alreadyAclUser || alreadyUser,
    acl_added: aclAdded,
    acl_patched: aclPatched,
    acl_user_blocks: blockCount,
  };
}
