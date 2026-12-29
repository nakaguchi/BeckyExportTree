// 本体を Becky! なしで実行する検証用ツール: exptest <元> <出力先> <名前> [中断までのミリ秒]
#include "../src/exporter.h"
#include <cstdio>
#include <io.h>
#include <fcntl.h>
#include <process.h>
static ExportOptions o; static ExportProgress p;
static unsigned __stdcall W(void*) { RunExport(o, p); return 0; }
int wmain(int c, wchar_t** v) {
    _setmode(_fileno(stdout), _O_U8TEXT);
    if (c < 4) return 2;
    o.srcRoot = v[1]; o.dstParent = v[2]; o.rootName = v[3];
    o.systemNames = {{L"!!!!inbox", L"受信箱"}, {L"!!!!outbox", L"送信箱"}, {L"!!!sent", L"送信済み"}, {L"!!!!agents", L"エージェント"}, {L"!trash", L"ごみ箱"}};
    ULONGLONG t = GetTickCount64();
    HANDLE h = (HANDLE)_beginthreadex(nullptr, 0, W, nullptr, 0, nullptr);
    if (WaitForSingleObject(h, c > 4 ? _wtoi(v[4]) : INFINITE) == WAIT_TIMEOUT) { p.cancel = true; WaitForSingleObject(h, INFINITE); }
    wprintf(L"result=%d folders=%u/%u total=%u written=%u failed=%u skipped=%u warn=%u bytes=%llu/%llu ms=%llu\nout=%s\n%s\n",
        (int)p.result.load(), p.foldersDone.load(), p.foldersTotal.load(), p.mailsTotal.load(), p.mailsWritten.load(), p.mailsFailed.load(),
        p.mailsSkipped.load(), p.warnings.load(), p.bytesDone.load(), p.bytesTotal.load(), GetTickCount64() - t, p.output().c_str(), p.message().c_str());
    return 0;
}
