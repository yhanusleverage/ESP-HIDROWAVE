import 'dotenv/config';
import { createServer } from 'http';
import { timingSafeEqual } from 'crypto';
import { provisionDevice } from './provision.js';

const PORT = Number(process.env.PROVISION_PORT || 8787);
const BIND = process.env.PROVISION_BIND || '0.0.0.0';
const TOKEN = String(process.env.PROVISION_TOKEN || '').trim();
const ACL_FILE = process.env.ACL_FILE || '/var/lib/mosquitto/acl';
const PASSWD_FILE = process.env.PASSWD_FILE || '/var/lib/mosquitto/passwd';
const DRY_RUN = String(process.env.DRY_RUN || '0') === '1';

function tokenOk(header) {
  if (!TOKEN || TOKEN.length < 16) return false;
  const raw = String(header || '');
  const got = raw.toLowerCase().startsWith('bearer ')
    ? raw.slice(7).trim()
    : raw.trim();
  const a = Buffer.from(got);
  const b = Buffer.from(TOKEN);
  if (a.length !== b.length) return false;
  return timingSafeEqual(a, b);
}

function send(res, status, body) {
  const json = JSON.stringify(body);
  res.writeHead(status, {
    'Content-Type': 'application/json',
    'Content-Length': Buffer.byteLength(json),
  });
  res.end(json);
}

function readBody(req) {
  return new Promise((resolve, reject) => {
    const chunks = [];
    let size = 0;
    req.on('data', (chunk) => {
      size += chunk.length;
      if (size > 4096) {
        reject(Object.assign(new Error('payload demasiado grande'), { status: 413 }));
        req.destroy();
        return;
      }
      chunks.push(chunk);
    });
    req.on('end', () => resolve(Buffer.concat(chunks).toString('utf8')));
    req.on('error', reject);
  });
}

const server = createServer(async (req, res) => {
  try {
    if (req.method === 'GET' && req.url === '/health') {
      send(res, 200, { ok: true, dry_run: DRY_RUN });
      return;
    }

    if (req.method !== 'POST' || req.url !== '/provision') {
      send(res, 404, { ok: false, error: 'not found' });
      return;
    }

    if (!tokenOk(req.headers.authorization)) {
      send(res, 401, { ok: false, error: 'unauthorized' });
      return;
    }

    const raw = await readBody(req);
    let body = {};
    try {
      body = raw ? JSON.parse(raw) : {};
    } catch {
      send(res, 400, { ok: false, error: 'json invalido' });
      return;
    }

    const deviceId = String(body.device_id || '').trim().toUpperCase();
    const mqttPass = String(body.mqtt_pass || '');
    const result = provisionDevice({
      deviceId,
      mqttPass,
      aclFile: ACL_FILE,
      passwdFile: PASSWD_FILE,
      dryRun: DRY_RUN,
    });
    console.log(
      `[provision] device=${result.device_id} created=${result.created} already=${result.already_existed} acl_added=${result.acl_added} acl_patched=${result.acl_patched}`
    );
    send(res, 200, result);
  } catch (error) {
    const status = error.status || 500;
    console.error('[provision] error', error.message);
    send(res, status, { ok: false, error: error.message || 'error interno' });
  }
});

if (!TOKEN || TOKEN.length < 16) {
  console.error('[provision] PROVISION_TOKEN ausente o demasiado corto');
  process.exit(1);
}

server.listen(PORT, BIND, () => {
  console.log(`[provision] listen ${BIND}:${PORT} dry_run=${DRY_RUN ? 1 : 0}`);
});
