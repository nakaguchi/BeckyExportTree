"""エキスポート結果を、C++ 側とは独立した実装で元データと照合する。
usage: verify.py <元フォルダ> <出力フォルダ> [--prefix]   (--prefix: 中断した出力の検証)
"""
import os, re, sys, collections, ctypes

SYS = {'!!!!inbox': '受信箱', '!!!!outbox': '送信箱', '!!!sent': '送信済み', '!!!!agents': 'エージェント', '!trash': 'ごみ箱'}
L = lambda p: '\\\\?\\' + os.path.abspath(p)
T = collections.Counter()
TRIM = '--notrim' not in sys.argv  # 添付名先頭の空白を無視して探す
bad = []


def ansi(b):
    # Python の 'mbcs' は不正な並びの扱いが Windows の既定と異なるので API を直接使う
    if not b:
        return ''
    buf = ctypes.create_unicode_buffer(len(b) + 1)
    return buf[:ctypes.windll.kernel32.MultiByteToWideChar(0, 0, b, len(b), buf, len(b))]


def expected(d, s):
    end = s.find(b'\r\n.\r\n')
    s = s[:end + 2] if end >= 0 else s
    s = re.sub(rb'(?m)^\.\.', b'.', s)
    head, sep, body = s.partition(b'\r\n\r\n')
    head = re.sub(rb'(?mi)^X-Becky-Status:.*(?:\r\n[ \t].*)*(?:\r\n|\Z)', b'', head + b'\r\n')
    s = head + (sep[2:] if sep else b'') + body

    def inc(m):
        q = ansi(m[1])
        p = L(d + '\\#Attach\\' + q)
        if TRIM and not os.path.isfile(p):
            i, _, f = q.rpartition('\\')
            p = L(d + '\\#Attach\\' + i + '\\' + f.lstrip(' \u3000'))
        if not q or re.search(r'[:*?"<>|/]', q) or '..' in q.split('\\') or not os.path.isfile(p):
            T['missing attachment'] += 1
            return m[0]
        T['attachment'] += 1
        a = open(p, 'rb').read()
        return b'\r\n' + a + (b'' if a.endswith(b'\n') or not a else b'\r\n')
    return re.sub(rb'(?mi)^X-Becky-Include:[ \t]*(.*?)\r\n\r\n', inc, s)


def folder(d, out, prefix):
    recs = []
    if os.path.exists(L(d + '\\Folder.idx')):
        for l in open(L(d + '\\Folder.idx'), 'rb').read().split(b'\n')[1:]:
            c = l.rstrip(b'\r').split(b'\x01')
            if len(c) > 11:
                # 壊れた日時（32bit を超える値）は使わず、受信日時で代用する
                t = next((x for x in (int(c[k], 16) for k in (8, 9, 10)) if 0 < x <= 0xffffffff), 0)
                recs.append((t, c[2].decode(), int(c[0], 16)))
    recs.sort(key=lambda r: r[0])
    files = sorted(f for f in os.listdir(L(out)) if f.endswith('.eml'))
    if files != ['m%06d.eml' % i for i in range(len(files))]:
        bad.append(('numbering', out))
    i = 0
    H = {}
    for t, b, o in recs:
        p = L(d + '\\' + b + '.bmf')
        if not os.path.exists(p):
            T['no bmf'] += 1
            continue
        if i >= len(files):
            if not prefix:
                bad.append(('missing mail', out, i))
            break
        if b not in H:
            if len(H) > 200:
                H.clear()
            H[b] = open(p, 'rb').read()
        fp = L(out + '\\' + files[i])
        if open(fp, 'rb').read() != expected(d, H[b][o:]if len(H[b]) < 2_000_000 else H[b][o:o + 60_000_000]):
            bad.append(('content', out, files[i], b, o))
        if t and int(os.stat(fp).st_mtime) != t:
            bad.append(('mtime', out, files[i]))
        T['mails'] += 1
        i += 1
    if i < len(files):
        bad.append(('extra files', out, len(files) - i))
    T['folders'] += 1


def walk(d, out, prefix):
    if os.path.exists(L(d + '\\Folder.idx')) or os.path.exists(L(d + '\\Folder.ini')):
        if not os.path.isdir(L(out)):
            if not prefix:
                bad.append(('missing dir', out))
            return
        folder(d, out, prefix)
    for e in os.scandir(L(d)):
        if e.is_dir() and e.name.lower() not in ('#attach', '#memo', '#tml'):
            walk(d + '\\' + e.name, out + '\\' + SYS.get(e.name.lower(), e.name), prefix)


walk(sys.argv[1], sys.argv[2], '--prefix' in sys.argv)
print(dict(T))
print('NG', len(bad)) if bad else print('ALL OK')
for b in bad[:10]:
    print('  ', b)
sys.exit(bool(bad))
