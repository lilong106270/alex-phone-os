#!/usr/bin/env node
/* HTTP2-S1 fixture: Node's built-in HTTP/2 (nghttp2)
   secure server with the TLS-S1 test PKI (srv-rsa).
   Usage: http2-fixture.js <log> <port> <h2|h1>
     h2: ALPN h2 + http/1.1 (allowHTTP1)
     h1: ALPN http/1.1 only (the fallback leg and the
         performance baseline: same pages, same
         delays, no multiplexing)
   Every request is logged with connection id, stream
   id, negotiated ALPN and timing so the drive can
   assert multiplexing (many streams, few conns) and
   measure the h1.1-vs-h2 page-load difference from
   server-side timestamps. */
'use strict';
const fs = require('fs');
const path = require('path');
const http2 = require('http2');
const https = require('https');
const zlib = require('zlib');

const LOG = process.argv[2];
const PORT = parseInt(process.argv[3], 10);
const MODE = process.argv[4] || 'h2';
const ROOT = path.dirname(__dirname);
const tlsdir = path.join(ROOT, 'state', 'tls-s1');

function log(line) {
  fs.appendFileSync(LOG, (Date.now() / 1000).toFixed(3) +
    ' ' + line + '\n');
}

/* 120x80 four-quadrant PNG, colour varies with n */
function png(n) {
  const w = 120, h = 80;
  const raw = Buffer.alloc(h * (1 + w * 3));
  for (let y = 0; y < h; y++) {
    const row = y * (1 + w * 3);
    raw[row] = 0;
    for (let x = 0; x < w; x++) {
      const o = row + 1 + x * 3;
      raw[o] = (32 * n + x) & 0xff;
      raw[o + 1] = (32 * n + y) & 0xff;
      raw[o + 2] = 200;
    }
  }
  function chunk(type, data) {
    const len = Buffer.alloc(4);
    len.writeUInt32BE(data.length);
    const td = Buffer.concat([Buffer.from(type), data]);
    const crc = Buffer.alloc(4);
    crc.writeUInt32BE(zlib.crc32(td) >>> 0);
    return Buffer.concat([len, td, crc]);
  }
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(w, 0);
  ihdr.writeUInt32BE(h, 4);
  ihdr[8] = 8; ihdr[9] = 2;
  return Buffer.concat([
    Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]),
    chunk('IHDR', ihdr),
    chunk('IDAT', zlib.deflateSync(raw)),
    chunk('IEND', Buffer.alloc(0)),
  ]);
}

const IMG_DELAY = 400;

function page(title, body) {
  return '<!doctype html><html><head><title>' + title +
    '</title></head><body>' + body + '</body></html>';
}

function imgs(n, delay) {
  let s = '';
  for (let i = 0; i < n; i++)
    s += '<img src="/img?n=' + i + '&d=' + delay + '">';
  return s;
}

const H2_PAGE = page('H2 Page',
  '<h1>HTTP2 fixture</h1>' + imgs(8, 120) +
  '<script>' +
  'fetch("/api.json").then(r=>r.json()).then(j=>' +
  'console.log("H2 fetch="+j.tag));' +
  'fetch("/echo",{method:"POST",' +
  'headers:{"Content-Type":"text/plain"},' +
  'body:"ping-h2-body"}).then(r=>r.text()).then(t=>' +
  'console.log("H2 echo="+t));' +
  'var ps=[];for(var i=0;i<6;i++)' +
  'ps.push(fetch("/api.json?i="+i).then(r=>r.json()));' +
  'Promise.all(ps).then(a=>' +
  'console.log("H2 par="+a.length));' +
  '</script>');

const PERF_PAGE = page('Perf Page',
  '<h1>perf</h1>' + imgs(12, IMG_DELAY));

let connSeq = 0;
const connIds = new WeakMap();

/* h1 mode is a plain https server: Node's http2
   server selects h2 whenever offered, ignoring an
   ALPNProtocols restriction to http/1.1 */
const tlsOpts = {
  key: fs.readFileSync(path.join(tlsdir, 'srv-rsa.key')),
  cert: fs.readFileSync(path.join(tlsdir, 'srv-rsa.crt')),
};
const server = MODE === 'h2'
  ? http2.createSecureServer({
      ...tlsOpts, allowHTTP1: true,
      ALPNProtocols: ['h2', 'http/1.1'] })
  : https.createServer({
      ...tlsOpts, ALPNProtocols: ['http/1.1'] });

server.on('session', (session) => {
  const id = ++connSeq;
  connIds.set(session, id);
  const sock = session.socket;
  log('CONN id=' + id + ' alpn=' +
      (sock.alpnProtocol || 'none') + ' mode=' + MODE);
  session.on('error', (e) =>
    log('SESSION-ERR id=' + id + ' ' + e.code));
  session.on('goaway', (code, lastId) =>
    log('GOAWAY-IN id=' + id + ' code=' + code +
        ' last=' + lastId));
  session.on('ping', () => log('PING-IN id=' + id));
});

server.on('sessionError', (e) =>
  log(`SESSERR ${e.code || ''} ${e.message}`));
server.on('stream', (stream, headers) => {
  const sid = stream.id;
  const cid = connIds.get(stream.session) || 0;
  const method = headers[':method'];
  const p = headers[':path'];
  log('REQ conn=' + cid + ' stream=' + sid + ' ' +
      method + ' ' + p + ' authority=' +
      headers[':authority'] + ' ua=' +
      (headers['user-agent'] || '-') + ' cookie=' +
      (headers['cookie'] || '-'));
  handle(stream, method, p, headers, cid, sid);
});

server.on('request', (req, res) => {
  /* HTTP/1.1 leg (allowHTTP1); the compat layer also
     emits 'request' for h2 streams - those belong to
     the 'stream' handler above */
  if (req.httpVersionMajor === 2) return;
  const cid = ++connSeq;
  log('REQ conn=' + cid + ' stream=h1 ' + req.method +
      ' ' + req.url + ' authority=' +
      (req.headers.host || '-') + ' ua=' +
      (req.headers['user-agent'] || '-') + ' cookie=' +
      (req.headers.cookie || '-'));
  const chunks = [];
  req.on('data', (c) => chunks.push(c));
  req.on('end', () => {
    const body = Buffer.concat(chunks);
    route(req.method, req.url, req.headers, body,
          (status, hdrs, payload) => {
            res.writeHead(status, hdrs);
            res.end(payload);
            log('RESP conn=' + cid + ' stream=h1 ' +
                req.url + ' status=' + status);
          });
  });
});

function handle(stream, method, p, headers, cid, sid) {
  const chunks = [];
  stream.on('data', (c) => chunks.push(c));
  stream.on('end', () => {
    const body = Buffer.concat(chunks);
    route(method, p, headers, body,
          (status, hdrs, payload) => {
            const h = { ':status': status };
            for (const k in hdrs) h[k] = hdrs[k];
            stream.respond(h);
            stream.end(payload);
            log('RESP conn=' + cid + ' stream=' + sid +
                ' ' + p + ' status=' + status);
          });
  });
}

function route(method, p, headers, body, reply) {
  const u = new URL(p, 'https://x');
  const pathname = u.pathname;
  if (pathname === '/h2.html')
    return reply(200, { 'content-type': 'text/html',
      'set-cookie': 'h2sess=abc123; Path=/' },
      Buffer.from(H2_PAGE));
  if (pathname === '/perf.html')
    return reply(200, { 'content-type': 'text/html' },
      Buffer.from(PERF_PAGE));
  if (pathname === '/img') {
    const n = parseInt(u.searchParams.get('n') || '0', 10);
    const d = parseInt(u.searchParams.get('d') || '0', 10);
    return setTimeout(() =>
      reply(200, { 'content-type': 'image/png' },
        png(n)), d);
  }
  if (pathname === '/api.json')
    return reply(200,
      { 'content-type': 'application/json' },
      Buffer.from('{"tag":"h2-api","n":2}'));
  if (pathname === '/echo')
    return reply(200, { 'content-type': 'text/plain' },
      Buffer.from('echo:' + body.toString()));
  if (pathname === '/redir')
    return reply(302, { location: '/h2.html' },
      Buffer.alloc(0));
  if (pathname === '/big.txt') {
    const big = Buffer.alloc(60000, 'x');
    big.write('H2-BIG-START');
    big.write('H2-BIG-END', big.length - 10);
    return reply(200, { 'content-type': 'text/plain' },
      big);
  }
  if (pathname === '/form.html')
    return reply(200, { 'content-type': 'text/html' },
      Buffer.from(page('Form Page',
        '<form action="/echo" method="post">' +
        '<input name="q" value="h2form">' +
        '<input type="submit" value="Go"></form>')));
  if (pathname === '/flow.html')
    return reply(200, { 'content-type': 'text/html' },
      Buffer.from(page('Flow Page',
        '<script>var b="";for(var i=0;i<1500;i++)b+="x";' +
        'fetch("https://127.0.0.1:8482/raw.html")' +
        '.then(r=>r.text()).then(()=>fetch(' +
        '"https://127.0.0.1:8482/flow-echo",' +
        '{method:"POST",headers:' +
        '{"Content-Type":"text/plain"},body:b})' +
        '.then(r=>r.text()).then(t=>' +
        'console.log("H2 flow="+t)));</script>')));
  if (pathname === '/chunked.html') {
    /* no content-length: node streams it; the guest
       synthesizes chunked framing */
    return reply(200, { 'content-type': 'text/html' },
      Buffer.from(page('Chunked Page',
        '<p>chunked-over-h2</p>')));
  }
  return reply(404, { 'content-type': 'text/plain' },
    Buffer.from('not found'));
}

server.listen(PORT, '127.0.0.1', () =>
  log('LISTEN port=' + PORT + ' mode=' + MODE));
