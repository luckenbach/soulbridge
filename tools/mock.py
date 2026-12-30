#!/usr/bin/env python3
"""Desk mock of the SoulBridge firmware's HTTP/WebSocket API for UI testing.
python3 tools/mock.py [port]  -> http://localhost:8787/"""
import asyncio, json, sys, os, time, re
from aiohttp import web
HERE = os.path.dirname(os.path.abspath(__file__))
PAGE = os.path.join(HERE, '..', 'web', 'index.html')
SRC = os.path.join(HERE, '..', 'src')
def raw(file, name):  # a page kept in a C++ raw string, read on each request so it stays in sync
    m = re.search(name + r'\[\][^=]*=\s*R"HTML\((.*?)\)HTML"', open(os.path.join(SRC, file), encoding='utf-8').read(), re.S)
    return web.Response(text=m.group(1), content_type='text/html', headers={'Cache-Control': 'no-store'})
st = dict(t='s', ch=1, name='Phone', deck='', couple=1, mode='idle', coord=0, busy=0, scan=0, note='', ssid='SoulBridge', ssidBase='SoulBridge', renamed=0,
          rooms=[dict(code='4C1E', seats=4, game=1, ch=1, old=0), dict(code='77F0', seats=2, game=0, ch=6, old=1)])
clients = []; ctl = [None]
ME = 'A1B2C3D4'
def seat(o='00000000', n='', l=40, me=0, host=0, d=''):
    return dict(o=o, n=n, d=d, l=l, r=1, me=me, host=host, pc=1, p=0, e=0, x=0, m=[0]*6, ox=[-1]*9, ca=[0]*4, cb=[0]*4)
OPT = [3, 4, 21, 9, 17, 5, 6, 7, 18]  # main.cpp OptionalSeat order
T0 = [None]
async def push():
    out = dict(st); out['clk'] = int((time.time() - T0[0]) * 1000) if T0[0] else 0
    if 'seat' in out: out['seat'] = [dict(x, ca=x['ca'][:st['seats']], cb=x['cb'][:st['seats']]) for x in st['seat']]
    for c in clients: await c.send_str(json.dumps(out))
async def roles():
    for c in clients: await c.send_str(json.dumps(dict(t='role', ctl=c is ctl[0], slot=0 if c is ctl[0] else -1)))
def room(code, coord):
    st.update(mode='joined', coord=coord, code=code, seats=4, started=0, sel=0 if coord else -1, claiming=-1, recovering=0,
              turnOn=1, turnKnown=1, active=0, canPass=0, turns=0, rej=0, conflict=0, life0=40,
              storm=0, dn=-1, seat=[seat(ME, st['name'], me=1, host=1, d=st['deck']) if coord else seat('5E6F7081', 'Rowan', host=1, d='Atraxa superfriends'), seat(), seat(), seat()])
def run(cmd):
    v, *a = cmd.split(' ', 1); a = a[0] if a else ''
    if v == 'name': st['name'] = a[:15]; return True, 'Name set to %s.' % a[:15]
    if v == 'deck': st['deck'] = a[:27]; return True, 'Deck set.'
    if v == 'couple': st['couple'] = int(a); return True, 'ok'
    if v == 'turns': st['turnOn'] = int(a); return True, 'ok'
    if v == 'partner':
        i, on = map(int, a.split()); st['seat'][i]['pc'] = 2 if on else 1; return True, 'ok'
    if v == 'ctr':
        f = list(map(int, a.split())); i, t, d = f[:3]; ref = f[3] if len(f) > 3 else 255; x = st['seat'][i]
        if t == 20: st['storm'] = max(0, st['storm'] + d)
        elif t == 8: st['dn'] = min(1, max(0, max(0, st['dn']) + d))
        elif t in OPT:
            k = OPT.index(t); toggle = t in (5, 6, 7, 18)
            v = max(0, x['ox'][k]) + d
            if v < 0 or (toggle and v > 1): return False, 'Not available yet.'
            if t in (5, 6) and v:  # one holder
                for y in st['seat']: y['ox'][k] = 0 if y['ox'][k] > 0 else y['ox'][k]
            x['ox'][k] = v
        elif t == 10:
            k, j = ('cb', ref - 6) if ref >= 6 else ('ca', ref)
            if x[k][j] + d < 0: return False, 'Not available yet.'
            x[k][j] += d
            if st['couple']: x['l'] -= d
        elif t in (0, 1, 2): key = 'pex'[t]; x[key] = max(0, x[key] + d)
        elif 11 <= t <= 16: x['m'][t - 11] = max(0, x['m'][t - 11] + d)
        return True, '%+d sent.' % d
    if v == 'rooms': return True, 'Rooms refreshed.'
    if v == 'host': c, n, l = a.split(); room(c, 1); st['seats'] = int(n); st['seat'] = st['seat'][:int(n)]; return True, 'Hosting %s.' % c
    if v == 'join': room(a, 0); return True, 'Joining %s on channel 1.' % a
    if v == 'claim':
        i = int(a); st['seat'][i] = seat(ME, st['name'], me=1, d=st['deck']); st['sel'] = i; return True, 'Claim sent for seat %d.' % (i+1)
    if v == 'start':
        st['seat'][1] = seat('5E6F7081', 'Rowan', d='Atraxa superfriends'); st['seat'][2] = seat('92A3B4C5', 'Mika', d='Mono red goblins')
        st.update(started=1, turns=1, canPass=1, canPassAny=1); T0[0] = time.time(); return True, 'Game starting.'
    if v == 'life':
        i, d = map(int, a.split()); st['seat'][i]['l'] += d; return True, 'Seat %d %+d sent.' % (i+1, d)
    if v == 'pass':
        st['active'] = (st['active'] + 1) % st['seats']; st['canPass'] = int(st['active'] == st['sel'] or st['seat'][st['active']]['o'] == '00000000'); st['turns'] += 1; return True, 'Turn passed.'
    if v == 'passfor':
        st['active'] = (st['active'] + 1) % st['seats']; st['canPass'] = int(st['active'] == st['sel'] or st['seat'][st['active']]['o'] == '00000000'); st['turns'] += 1; return True, 'Turn passed (override).'
    if v == 'leave': st.update(mode='idle', coord=0); return True, 'Left the room.'
    if v == 'scan': return True, 'Scanning all channels.'
    if v == 'wifi':  # wifi NAME<TAB>PASS | wifi reset (the mock never restarts anything)
        name = 'SoulBridge' if a == 'reset' else a.split('\t')[0]
        st.update(ssid=name, ssidBase=name, renamed=0); return True, 'Saved. Restarting Wi-Fi as %s.' % name
    return False, 'Unknown command.'
CTL_TOKEN = ['']
async def ws(req):
    w = web.WebSocketResponse(heartbeat=None); await w.prepare(req); clients.append(w)
    await roles(); await push()
    async for m in w:
        t = m.data
        if t.startswith('hello'):  # firmware rules: token match reclaims, first browser becomes player
            tok = t[6:].strip()
            if tok and tok == CTL_TOKEN[0]: ctl[0] = w
            elif ctl[0] is None and (not CTL_TOKEN[0] or not tok): ctl[0] = w; CTL_TOKEN[0] = tok
            await roles(); await push(); continue
        if t.startswith('takeover'):
            ctl[0] = w; CTL_TOKEN[0] = t[9:].strip() or CTL_TOKEN[0]; await roles(); continue
        if w is not ctl[0]: await w.send_str(json.dumps(dict(t='r', ok=False, cmd=t, msg='View only'))); continue
        ok, msg = run(t); await w.send_str(json.dumps(dict(t='r', ok=ok, cmd='wifi' if t.startswith('wifi ') else t, msg=msg))); await push()
    clients.remove(w)
    if ctl[0] is w: ctl[0] = None; await roles()
    return w
async def page(req): return web.FileResponse(PAGE)
def admin_status(req):  # shape of buildAdminStatus() in main.cpp
    on = ctl[0] is not None
    slots = [dict(slot=0, name=st['name'], claimed=True, online=on, ws=7 if on else 0, room=st['mode']),
             dict(slot=1, name='Player 2', claimed=True, online=False, ws=0, room='idle'),
             dict(slot=2, name='Player 3', claimed=False, online=False, ws=0, room='idle'),
             dict(slot=3, name='Player 4', claimed=False, online=False, ws=0, room='idle')]
    br = [dict(ws=7 + i, ip='192.168.4.%d' % (2 + i), slot=0 if c is ctl[0] else -1, stalled=False) for i, c in enumerate(clients)]
    return web.json_response(dict(uptime=int(time.time() - BOOT), heap=148 * 1024, stations=max(1, len(clients)), sockets=len(clients), slots=slots, browsers=br))
BOOT = time.time() - 47 * 60
PRINT = dict(state='idle', msg='', printer='66:32:a1:a0:49:8e', printed=3, lastMs=890, queued=0)
async def ok(req): await req.read(); return web.json_response(dict(ok=True))
app = web.Application(); app.router.add_get('/', page); app.router.add_get('/ws', ws)
app.router.add_get('/admin', lambda r: raw('main.cpp', 'AdminPage')); app.router.add_get('/admin/status', admin_status)
app.router.add_post('/admin/kick', ok); app.router.add_post('/admin/reset', ok)
app.router.add_get('/print', lambda r: raw('printer.cpp', 'Page')); app.router.add_get('/print/status', lambda r: web.json_response(PRINT))
for u in ('/print/image', '/print/text', '/print/forget'): app.router.add_post(u, ok)
web.run_app(app, host='127.0.0.1', port=int(sys.argv[1]) if len(sys.argv) > 1 else 8787)
