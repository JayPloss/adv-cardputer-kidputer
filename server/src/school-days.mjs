// Smart alarms: each kid's school days, one table per device user (docs/smart-alarms.md, "Table JSON").
// The generator on paqman (tools/morning/morning-brief.py) uploads with an admin key; each device fetches only
// its own. server.mjs calls initSchoolDays() once, then handleSchoolDays() after a request is authenticated.
// File: <dataDir>/school-days/<user>.json, replaced whole by each upload.
import { createHash } from 'node:crypto';
import { mkdirSync, readFileSync, renameSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { addDays, easternDate, validDate } from './morning.mjs';

export const MAX_TABLE_BYTES = 12 * 1024;
export const MAX_DAYS = 400;
export const MAX_SHIFT_MINUTES = 180;
export const MAX_REASONS = 80;
export const MAX_REASON_CHARS = 60;

let db;
let rootDir;

export function initSchoolDays(database, dataDir) {
  db = database;
  rootDir = join(dataDir, 'school-days');
  mkdirSync(rootDir, { recursive: true });
}

// Returns the normalized table (known fields only, in contract order, without version) or null.
export function validateTable(input) {
  if (!input || typeof input !== 'object' || Array.isArray(input)) return null;
  const { from, days } = input;
  if (typeof from !== 'string' || !validDate(from)) return null;
  if (typeof days !== 'string' || !new RegExp(`^[SGNW]{1,${MAX_DAYS}}$`).test(days)) return null;
  const last = addDays(from, days.length - 1);
  const inside = (date) => typeof date === 'string' && validDate(date) && date >= from && date <= last;
  const shift = {};
  const shifts = input.shift ?? {};
  if (!shifts || typeof shifts !== 'object' || Array.isArray(shifts)) return null;
  for (const [date, minutes] of Object.entries(shifts)) {
    if (!inside(date) || !Number.isInteger(minutes) || minutes < 1 || minutes > MAX_SHIFT_MINUTES) return null;
    shift[date] = minutes;
  }
  const reasons = input.why ?? [];
  if (!Array.isArray(reasons) || reasons.length > MAX_REASONS) return null;
  const why = [];
  for (const reason of reasons) {
    if (!reason || typeof reason !== 'object' || Array.isArray(reason)) return null;
    if (!inside(reason.from) || !inside(reason.to) || reason.to < reason.from) return null;
    for (const lang of ['fr', 'en']) {
      if (typeof reason[lang] !== 'string' || [...reason[lang]].length > MAX_REASON_CHARS) return null;
    }
    if (!reason.fr && !reason.en) return null;
    why.push({ from: reason.from, to: reason.to, fr: reason.fr, en: reason.en });
  }
  return { from, days, shift, why };
}

function deviceUserExists(user) {
  const row = db.prepare('SELECT kind, revoked_at FROM users WHERE id = ?').get(user);
  return Boolean(row && row.kind === 'device' && !row.revoked_at);
}

const tableFile = (user) => join(rootDir, `${user}.json`);

function writeAtomic(file, content) {
  const temp = `${file}.tmp-${process.pid}`;
  writeFileSync(temp, content, { mode: 0o600 });
  renameSync(temp, file);
}

export async function handleSchoolDays(req, res, url, user, ctx) {
  const { json } = ctx;
  const send = (status, value) => { json(res, status, value); return true; };

  const hub = url.pathname.match(/^\/api\/hub\/school-days\/([a-z0-9_-]{1,40})$/);
  if (hub) {
    if (req.method !== 'PUT') return send(405, { error: 'method_not_allowed' });
    if (ctx.webUser(req) && !ctx.sameOrigin(req)) return send(403, { error: 'origin_rejected' });
    if (db.prepare('SELECT role FROM users WHERE id = ?').get(user)?.role !== 'admin') return send(403, { error: 'admin_only' });
    const target = hub[1];
    if (!deviceUserExists(target)) return send(404, { error: 'unknown_device_user' });
    let input;
    try { input = await ctx.body(req, MAX_TABLE_BYTES * 2); } catch (error) {
      return send(error.message === 'body_too_large' ? 413 : 400, { error: error.message === 'body_too_large' ? 'table_too_large' : 'invalid_json' });
    }
    const table = validateTable(input);
    if (!table) return send(400, { error: 'invalid_table' });
    // A table that starts more than a week away from today is a generator bug, not a schedule.
    const today = easternDate();
    if (table.from < addDays(today, -7) || table.from > addDays(today, 7)) return send(400, { error: 'from_out_of_range' });
    const version = createHash('sha256').update(JSON.stringify(table)).digest('hex').slice(0, 8);
    const content = JSON.stringify({ version, ...table });
    if (Buffer.byteLength(content) > MAX_TABLE_BYTES) return send(413, { error: 'table_too_large', max_bytes: MAX_TABLE_BYTES });
    writeAtomic(tableFile(target), content);
    return send(200, { ok: true, user: target, version, from: table.from, days: table.days.length });
  }

  if (url.pathname !== '/api/device/school-days') return false;
  if (req.method !== 'GET') return send(405, { error: 'method_not_allowed' });
  const device = ctx.deviceUser(req);
  if (!device) return send(401, { error: 'device_token_required' });
  let content;
  try { content = readFileSync(tableFile(device)); } catch { return send(404, { error: 'no_school_days' }); }
  res.writeHead(200, { 'content-type': 'application/json; charset=utf-8', 'content-length': content.length, 'cache-control': 'no-store' });
  res.end(content);
  return true;
}
