"""合成データによる異常系テスト。usage: synthetic.py <exptest.exe> <作業フォルダ(新規)>"""
import os, subprocess, sys, time
exe, W = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
os.makedirs(W)
V = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'verify.py')
def mail(i, body, extra=b''):
    return b'Return-Path: <a@b>\r\nX-Becky-Status: 1;\r\n folded\r\nMessage-ID: <%d@t>\r\nSubject: s%d\r\n' % (i, i) + extra + b'\r\n' + body
def rec(off, i, bmf, date, size):
    return b'\x01'.join([b'%x' % off, b'%x' % (1000 + i), bmf, b'subj', b'to', b'from', b'<%d@t>' % i, b'', b'%x' % date, b'0', b'0', b'%x' % size, b'0', b'0', b'3', b'', b'', b'', b'', b';;', b'', b'1'])
def write(d, items, bmf=b'aaaa0001'):
    os.makedirs(d, exist_ok=True)
    out, idx, off = [], [b'2.83.02'], 0
    for i, date, m in items:
        idx.append(rec(off, i, bmf, date, len(m))); out.append(m + b'.\r\n'); off += len(m) + 3
    return b''.join(out), b'\r\n'.join(idx) + b'\r\n'
def put(d, data, idx, bmf='aaaa0001'):
    # Becky! と同様に一時ファイルから置き換える
    for n, b in ((bmf + '.bmf', data), ('Folder.idx', idx)):
        open(d + '\\_t', 'wb').write(b)
        for _ in range(200):
            try: os.replace(d + '\\_t', d + '\\' + n); break
            except PermissionError: time.sleep(.01)
        else: raise SystemExit('cannot replace ' + n)
def run(src, name, wait=True):
    p = subprocess.Popen([exe, src, W, name], stdout=subprocess.PIPE)
    return p.communicate()[0].decode('utf-8') if wait else p
ok = True
def check(name, c, info=''):
    global ok; ok &= bool(c); print('PASS' if c else 'FAIL', name, info if not c else '')

# 1. 特殊な内容
d = W + '\\src1'; T0 = 1000000000
att = d + '\\#Attach\\x@y'; os.makedirs(att)
open(att + '\\a.bin.b64', 'wb').write(b'QUJD\r\n' * 100000)
open(att + '\\noeol.b64', 'wb').write(b'QUJD')
open(d + '\\secret.txt', 'wb').write(b'SECRET')
I = lambda p: (b'--B\r\nContent-Transfer-Encoding: base64\r\nX-Becky-Include: ' + p + b'\r\n\r\n--B--\r\n')
items = [(0, T0 + 50, mail(0, b'..dot\r\n...\r\n...three\r\nend\r\n')),
         (1, T0 + 10, mail(1, b'x' * 700000 + b'\r\n' + b'..y' * 90000 + b'\r\n..z\r\n')),
         (2, T0 + 30, mail(2, I(b'x@y\\a.bin.b64') + I(b'x@y\\noeol.b64') + I(b'x@y\\' + '\u3000 noeol.b64'.encode('cp932')))),
         (3, T0 + 20, mail(3, I(b'x@y\\none.b64') + I(b'..\\secret.txt'))),
         (4, T0 + 30, mail(4, b'')), (5, 0, mail(5, b'no date\r\n')),
         (6, 0xF0000000, mail(6, b'\r\n\r\nfuture\r\n')),
         (7, T0 + 40, mail(7, b'', b'X-Becky-Include: x@y\\a.bin.b64\r\n'))]
data, idx = write(d, items); put(d, data, idx)
o = run(d, 'out1'); r = subprocess.run([sys.executable, V, d, W + '\\out1'], capture_output=True)
check('special contents', r.returncode == 0 and 'written=8 failed=0' in o and 'warn=2' in o, o + r.stdout.decode('mbcs', 'replace'))
check('no traversal', b'SECRET' not in b''.join(open(W + '\\out1\\' + f, 'rb').read() for f in os.listdir(W + '\\out1')))
check('no overwrite', 'out1 (2)' in run(d, 'out1'))

# 2. 位置ずれ・終端なし・本文なし・壊れた索引行
d = W + '\\src2'; data, idx = write(d, [(i, T0 + i, mail(i, b'hello world %d\r\n' % i)) for i in range(4)])
idx += rec(50, 90, b'aaaa0001', T0, 5) + b'\r\n' + rec(10**9, 91, b'aaaa0001', T0, 5) + b'\r\n' + rec(0, 92, b'nofile', T0, 5) + b'\r\ngarbage\r\n'
put(d, data[:-6], idx); o = run(d, 'out2')
check('damaged data', 'result=1' in o and 'written=4 failed=4' in o and 'warn=1' in o, o)
check('contiguous numbers', sorted(f for f in os.listdir(W + '\\out2') if f[0] == 'm') == ['m%06d.eml' % i for i in range(4)])

# 3. 6 万通の処理中にフォルダが圧縮され、新着も加わる
d = W + '\\src3'; N = 60000
B = lambda i: mail(i, b'body %d\r\n' % i * (i % 7 + 1))
data, idx = write(d, [(i, T0 + i, B(i)) for i in range(N)]); put(d, data, idx)
p = run(d, 'out3', False); out = W + '\\out3'
while not os.path.isdir(out) or len(os.listdir(out)) < 3000: time.sleep(.05)
n0 = len(os.listdir(out))
keep = [i for i in range(N) if i % 3]
data, idx = write(d, [(i, T0 + i, B(i)) for i in keep + [N, N + 1]]); put(d, data, idx)
o = p.communicate()[0].decode('utf-8')
clean = {B(i).replace(b'X-Becky-Status: 1;\r\n folded\r\n', b''): i for i in range(N)}
got = [clean.get(open(out + '\\' + f, 'rb').read()) for f in sorted(os.listdir(out)) if f[0] == 'm']
check('compaction hit mid-run', n0 < N * .9, n0)
check('no corrupt / duplicate mail', None not in got and len(set(got)) == len(got) and got == sorted(got), o)
check('all surviving mails exported', set(keep) <= set(got), (len(set(keep) - set(got)), o))
print('ALL OK' if ok else 'FAILED'); sys.exit(not ok)
