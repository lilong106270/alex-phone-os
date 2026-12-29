#!/usr/bin/env node
/* H3-S1 fixture: HTTPS server (TLS-S1 test PKI srv-ec)
   that advertises Alt-Svc h3=":4433" so the guest
   fetch path upgrades to the guest-internal loopback
   QUIC origin.  /hello answers "hello tcp" here, so a
   response of "hello h3" proves the upgrade happened.
   Usage: h3-altsvc-fixture.js <log> <port> */
'use strict';
const fs = require('fs');
const path = require('path');
const https = require('https');

const LOG = process.argv[2];
const PORT = parseInt(process.argv[3], 10);
const ROOT = path.dirname(__dirname);
const tlsdir = path.join(ROOT, 'state', 'tls-s1');

function log(line) {
  fs.appendFileSync(LOG, (Date.now() / 1000).toFixed(3) +
    ' ' + line + '\n');
}

const server = https.createServer({
  key: fs.readFileSync(path.join(tlsdir, 'srv-ec.key')),
  cert: fs.readFileSync(path.join(tlsdir, 'srv-ec.crt')),
}, (req, res) => {
  log('REQ ' + req.method + ' ' + req.url);
  const headers = {
    'content-type': 'text/plain',
    'alt-svc': 'h3=":4433"; ma=3600',
    /* CORS-S1: the guest page fetches cross-origin */
    'access-control-allow-origin': '*',
  };
  if (req.url === '/altsvc') {
    res.writeHead(200, headers);
    res.end('altsvc tcp\n');
  } else if (req.url === '/hello') {
    res.writeHead(200, headers);
    res.end('hello tcp\n');
  } else {
    res.writeHead(404, headers);
    res.end('tcp not found\n');
  }
});
server.listen(PORT, '127.0.0.1', () => {
  log('LISTEN ' + PORT);
});
