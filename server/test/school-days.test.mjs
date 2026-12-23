// Smart alarms: the school-day table's checks in-process, then the hub upload and device fetch routes against a
// scratch server (docs/smart-alarms.md, "Table JSON").
import assert from 'node:assert/strict';
import { createHash, randomBytes, scryptSync } from 'node:crypto';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawn } from 'node:child_process';
import test from 'node:test';
import { addDays, easternDate } from '../src/morning.mjs';
import { validateTable } from '../src/school-days.mjs';

const sha = (value) => createHash('sha256').update(value).digest('hex');
const albieToken = randomBytes(24).toString('hex');
const jujuToken = randomBytes(24).toString('hex');
const hubToken = randomBytes(32).toString('base64url');
const salt = randomBytes(16);
const passwordHash = `scrypt$${salt.toString('hex')}$${scryptSync('pw', salt, 32).toString('hex')}`;
const dataDir = mkdtempSync(join(tmpdir(), 'supachat-school-days-'));
const port = 20197;
const base = `http://127.0.0.1:${port}`;
let child;

const today = easternDate();
const table = (extra = {}) => ({
  from: today,
  days: 'SSGNNWWS',
  shift: { [addDays(today, 7)]: 45 },
  why: [{ from: addDays(today, 2), to: addDays(today, 2), fr: 'Journée pédagogique (service de garde)', en: '' },
        { from: addDays(today, 3), to: addDays(today, 4), fr: 'Congé des Fêtes', en: '' }],
  ...extra,
});
const put = (path, token, payload) => fetch(`${base}${path}`, {
  method: 'PUT', headers: { authorization: `Bearer ${token}`, 'content-type': 'application/json' }, body: JSON.stringify(payload),
});
const get = (path, token) => fetch(`${base}${path}`, { headers: token ? { authorization: `Bearer ${token}` } : {} });

test('validateTable keeps a good table and refuses broken ones', () => {
  const good = validateTable(table());
  assert.deepEqual(Object.keys(good), ['from', 'days', 'shift', 'why']);
  assert.equal(validateTable({ ...table(), extra: 1 }).extra, undefined, 'unknown fields dropped');
  assert.equal(validateTable(table({ days: 'SSX' })), null, 'unknown letter');
  assert.equal(validateTable(table({ days: '' })), null);
  assert.equal(validateTable(table({ days: 'S'.repeat(401) })), null, 'over 400 days');
  assert.equal(validateTable(table({ from: '2026-02-30' })), null);
  assert.equal(validateTable(table({ shift: { [addDays(today, 8)]: 30 } })), null, 'shift past the end');
  assert.equal(validateTable(table({ shift: { [today]: 181 } })), null, 'shift over 180 minutes');
  assert.equal(validateTable(table({ shift: { [today]: 1.5 } })), null);
  assert.equal(validateTable(table({ why: [{ from: today, to: addDays(today, 9), fr: 'x', en: '' }] })), null, 'reason past the end');
  assert.equal(validateTable(table({ why: [{ from: today, to: today, fr: '', en: '' }] })), null, 'empty reason');
  assert.equal(validateTable(table({ why: [{ from: today, to: today, fr: 'é'.repeat(61), en: '' }] })), null, 'over 60 characters');
  assert.ok(validateTable(table({ why: [{ from: today, to: today, fr: 'é'.repeat(60), en: '' }] })), '60 accented characters fit');
});

test.before(async () => {
  child = spawn(process.execPath, ['--experimental-sqlite', 'src/server.mjs'], {
    cwd: join(import.meta.dirname, '..'),
    env: {
      PATH: process.env.PATH,
      SUPACHAT_HOST: '127.0.0.1', SUPACHAT_PORT: String(port), SUPACHAT_DATA_DIR: dataDir,
      SUPACHAT_SESSION_SECRET: randomBytes(32).toString('hex'), SUPACHAT_PAPA_PASSWORD_HASH: passwordHash,
      SUPACHAT_ALBIE_DEVICE_TOKEN_HASH: sha(albieToken), SUPACHAT_JUJU_DEVICE_TOKEN_HASH: sha(jujuToken),
      SUPACHAT_PAPA_HUB_TOKEN_HASH: sha(hubToken), SUPACHAT_PORTAL_HOST: 'supachat.net',
    },
    stdio: ['ignore', 'pipe', 'pipe'],
  });
  await new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error('server start timeout')), 5000);
    child.stdout.on('data', (d) => { if (String(d).includes('listening')) { clearTimeout(timer); resolve(); } });
    child.stderr.on('data', (d) => process.stderr.write(d));
    child.on('exit', (code) => reject(new Error(`server exited ${code}`)));
  });
});

test.after(async () => {
  if (child && child.exitCode === null) { const exited = new Promise((r) => child.once('exit', r)); child.kill(); await exited; }
  rmSync(dataDir, { recursive: true, force: true, maxRetries: 5, retryDelay: 100 });
});

test('only an admin uploads, only for a device user, and only a sane table', async () => {
  assert.equal((await put('/api/hub/school-days/albie', albieToken, table())).status, 403, 'a kid cannot upload');
  assert.equal((await put('/api/hub/school-days/albie', randomBytes(16).toString('hex'), table())).status, 401);
  assert.equal((await put('/api/hub/school-days/papa', hubToken, table())).status, 404, 'papa is not a device user');
  assert.equal((await put('/api/hub/school-days/albie', hubToken, table({ days: 'Q' }))).status, 400);
  assert.equal((await put('/api/hub/school-days/albie', hubToken, table({ from: addDays(today, 30), shift: {}, why: [] }))).status, 400, 'starts too far away');
});

test('each device fetches only its own table, versioned', async () => {
  assert.equal((await get('/api/device/school-days', albieToken)).status, 404, 'nothing uploaded yet');
  const first = await put('/api/hub/school-days/albie', hubToken, table());
  assert.equal(first.status, 200);
  const { version, days } = await first.json();
  assert.match(version, /^[0-9a-f]{8}$/); assert.equal(days, 8);
  const fetched = await get('/api/device/school-days', albieToken);
  assert.equal(fetched.status, 200);
  const body = await fetched.json();
  assert.equal(body.version, version); assert.equal(body.days, 'SSGNNWWS'); assert.equal(body.shift[addDays(today, 7)], 45);
  assert.equal((await get('/api/device/school-days', jujuToken)).status, 404, "Albie's table is not Julien's");
  assert.equal((await get('/api/device/school-days')).status, 401);
  assert.equal((await get('/api/device/school-days', hubToken)).status, 404, 'the hub key is Papa, who has no table');
  // Same table, same version; a change, a new one.
  assert.equal((await (await put('/api/hub/school-days/albie', hubToken, table())).json()).version, version);
  assert.notEqual((await (await put('/api/hub/school-days/albie', hubToken, table({ days: 'SSSNNWWS' }))).json()).version, version);
});
