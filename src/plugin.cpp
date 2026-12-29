// Becky! Internet Mail プラグイン: フォルダツリーの右クリックメニューからエキスポートを起動する
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <process.h>
#include <cstdio>
#include <string>

#include "exporter.h"
#include "resource.h"

#define PLUGIN_NAME "ExportTree"
#define PLUGIN_VERSION "1.0.0"
static const wchar_t kTitle[] = L"ExportTree";

// ---- Becky! プラグイン API（B2.exe がエクスポートしている関数） ----
enum { BKC_MENU_TREEVIEW = 2 };

struct BKPLUGININFO {
    char szPlugInName[80];
    char szVendor[80];
    char szVersion[80];
    char szDescription[256];
};

typedef void(CALLBACK* CommandProc)(HWND, LPARAM);
static struct {
    UINT(WINAPI* RegisterCommand)(LPCSTR comment, int target, CommandProc cb);
    LPCSTR(WINAPI* GetDataFolder)();
    LPCSTR(WINAPI* GetCurrentFolder)();
    LPCSTR(WINAPI* GetFolderDisplayName)(LPCSTR id);
} api;

static HINSTANCE g_inst;
static bool g_running;

template <class T> static bool Resolve(T& f, const char* name) {
    f = reinterpret_cast<T>(GetProcAddress(GetModuleHandleW(nullptr), name));
    return f != nullptr;
}
static bool InitApi() {
    static const bool ok = Resolve(api.RegisterCommand, "BKA_RegisterCommand") &&
                           Resolve(api.GetDataFolder, "BKA_GetDataFolder") &&
                           Resolve(api.GetCurrentFolder, "BKA_GetCurrentFolder") &&
                           Resolve(api.GetFolderDisplayName, "BKA_GetFolderDisplayName");
    return ok;
}

// ---- 名前の処理 ----
static std::wstring Safe(std::wstring s) { // フォルダ名に使えない文字を置き換える
    for (auto& c : s) if (c < 32 || wcschr(L"\\/:*?\"<>|", c)) c = L'_';
    while (!s.empty() && (s.back() == L' ' || s.back() == L'.')) s.pop_back();
    while (!s.empty() && s.front() == L' ') s.erase(0, 1);
    return s;
}

// "[メールボックス名]フォルダ名" から先頭の [..] を除く
static std::wstring DisplayName(const std::string& id) {
    std::wstring s = FromAnsi(api.GetFolderDisplayName(id.c_str()));
    if (!s.empty() && s[0] == L'[') {
        size_t e = s.rfind(L']');
        if (e != std::wstring::npos && e + 1 < s.size()) s = s.substr(e + 1);
    }
    return Safe(s);
}

static std::wstring MailboxName(const std::wstring& dir) {
    char b[256];
    // Mailbox.ini は ANSI なので A 版で読む
    int n = WideCharToMultiByte(CP_ACP, 0, dir.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string a(n, 0);
    WideCharToMultiByte(CP_ACP, 0, dir.c_str(), -1, &a[0], n, nullptr, nullptr);
    a.resize(n - 1);
    GetPrivateProfileStringA("Account", "Name", "", b, sizeof b, (a + "\\Mailbox.ini").c_str());
    return Safe(FromAnsi(b));
}

// ---- 進捗ダイアログ ----
struct Session {
    ExportOptions opt;
    ExportProgress pr;
    HANDLE thread = nullptr;
    ULONGLONG start = 0;
    bool finished = false;
};
static const UINT WM_ASKSPACE = WM_APP + 1;

static std::wstring Num(ULONGLONG v) {
    std::wstring s = std::to_wstring(v);
    for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert(i, L",");
    return s;
}
static std::wstring Size(ULONGLONG v) {
    wchar_t b[40];
    if (v >= 1ULL << 30) swprintf_s(b, L"%.2f GB", v / 1073741824.0);
    else swprintf_s(b, L"%.1f MB", v / 1048576.0);
    return b;
}
static std::wstring Time(ULONGLONG sec) {
    wchar_t b[40];
    swprintf_s(b, L"%llu:%02llu:%02llu", sec / 3600, sec / 60 % 60, sec % 60);
    return b;
}
static void SetText(HWND dlg, int id, const std::wstring& s) { // ちらつき防止のため変化時のみ
    wchar_t b[1024];
    GetDlgItemTextW(dlg, id, b, 1024);
    if (s != b) SetDlgItemTextW(dlg, id, s.c_str());
}

static void Update(HWND dlg, Session& s) {
    ExportProgress& p = s.pr;
    const ExportResult res = p.result;
    const unsigned total = p.mailsTotal, done = p.mailsWritten + p.mailsFailed + p.mailsSkipped;
    const ULONGLONG bt = p.bytesTotal, bd = p.bytesDone;
    const ULONGLONG sec = (GetTickCount64() - s.start) / 1000;

    SetText(dlg, IDC_FOLDER, p.folder());
    if (p.scanning && res == ExportResult::Running) {
        SetText(dlg, IDC_STATUS, p.cancel ? L"中断しています..." : L"メールの件数を調べています...");
        SetText(dlg, IDC_COUNT, Num(total) + L" 通");
        return;
    }
    // 小さなメールは件数、大きなメールは容量が時間を決めるので両方の平均を使う
    double f = ((total ? (double)done / total : 1) + (bt ? (double)bd / bt : 1)) / 2;
    if (f > 1) f = 1;
    SendDlgItemMessageW(dlg, IDC_BAR, PBM_SETPOS, (WPARAM)(f * 1000), 0);
    std::wstring c = L"メール: " + Num(p.mailsWritten) + L" / " + Num(total) + L" 通    フォルダ: " +
                     Num(p.foldersDone) + L" / " + Num(p.foldersTotal);
    if (p.mailsFailed) c += L"    エラー: " + Num(p.mailsFailed);
    if (p.warnings) c += L"    警告: " + Num(p.warnings);
    SetText(dlg, IDC_COUNT, c);
    SetText(dlg, IDC_BYTES, L"容量: " + Size(bd) + L" / " + Size(bt));
    std::wstring t = L"経過: " + Time(sec);
    if (res == ExportResult::Running) {
        wchar_t cap[80];
        swprintf_s(cap, L"%d%% - メールのエキスポート", (int)(f * 100));
        SetWindowTextW(dlg, cap);
        if (sec >= 5 && f > 0.002) t += L"    残り: 約 " + Time((ULONGLONG)(sec * (1 - f) / f));
        SetText(dlg, IDC_STATUS, p.cancel ? L"中断しています..." : L"エキスポートしています...");
    }
    SetText(dlg, IDC_TIME, t);
}

static void Finish(HWND dlg, Session& s) {
    KillTimer(dlg, 1);
    WaitForSingleObject(s.thread, INFINITE);
    s.finished = true;
    Update(dlg, s);
    const ExportResult res = s.pr.result;
    std::wstring st = res == ExportResult::Completed ? L"完了しました。"
                    : res == ExportResult::Cancelled ? L"中断しました。出力済みのファイルは残してあります。"
                                                     : L"エラーのため中止しました。";
    if (s.pr.mailsFailed || s.pr.warnings || s.pr.mailsSkipped) st += std::wstring(L" 詳細は ") + kLogFileName + L" を参照してください。";
    SetText(dlg, IDC_STATUS, st);
    SetText(dlg, IDC_FOLDER, s.pr.output());
    SetWindowTextW(dlg, L"メールのエキスポート");
    SetDlgItemTextW(dlg, IDCANCEL, L"閉じる");
    EnableWindow(GetDlgItem(dlg, IDCANCEL), TRUE);
    EnableWindow(GetDlgItem(dlg, IDC_OPENFOLDER), !s.pr.output().empty());
    if (res == ExportResult::Failed) MessageBoxW(dlg, s.pr.message().c_str(), kTitle, MB_ICONERROR);
    else MessageBeep(MB_OK);
}

static unsigned __stdcall Worker(void* p) {
    Session& s = *(Session*)p;
    RunExport(s.opt, s.pr);
    return 0;
}

static INT_PTR CALLBACK ProgressProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    Session* s = (Session*)GetWindowLongPtrW(dlg, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG:
        s = (Session*)lp;
        SetWindowLongPtrW(dlg, DWLP_USER, lp);
        SendDlgItemMessageW(dlg, IDC_BAR, PBM_SETRANGE32, 0, 1000);
        s->opt.confirmSpace = [dlg](ULONGLONG need, ULONGLONG avail) {
            return SendMessageW(dlg, WM_ASKSPACE, (WPARAM)&need, (LPARAM)&avail) == IDYES;
        };
        s->start = GetTickCount64();
        s->thread = (HANDLE)_beginthreadex(nullptr, 0, Worker, s, 0, nullptr);
        if (!s->thread) {
            MessageBoxW(dlg, L"処理を開始できませんでした。", kTitle, MB_ICONERROR);
            EndDialog(dlg, 0);
            return TRUE;
        }
        SetTimer(dlg, 1, 200, nullptr);
        Update(dlg, *s);
        return TRUE;
    case WM_TIMER:
        if (s->finished) return TRUE;
        if (s->pr.result != ExportResult::Running) Finish(dlg, *s);
        else Update(dlg, *s);
        return TRUE;
    case WM_ASKSPACE: {
        std::wstring m = L"出力先の空き容量が不足する可能性があります。\n\n必要な容量の目安: " + Size(*(ULONGLONG*)wp) +
                         L"\n空き容量: " + Size(*(ULONGLONG*)lp) + L"\n\n続行しますか？";
        SetWindowLongPtrW(dlg, DWLP_MSGRESULT, MessageBoxW(dlg, m.c_str(), kTitle, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2));
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_OPENFOLDER) {
            ShellExecuteW(dlg, L"open", s->pr.output().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (LOWORD(wp) == IDCANCEL) {
            if (s->finished) EndDialog(dlg, 0);
            else if (!s->pr.cancel &&
                     MessageBoxW(dlg, L"エキスポートを中断しますか？\n出力済みのファイルは残ります。", kTitle,
                                 MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES && !s->finished) {
                s->pr.cancel = true;
                EnableWindow(GetDlgItem(dlg, IDCANCEL), FALSE);
                Update(dlg, *s);
            }
        }
        return TRUE;
    }
    return FALSE;
}

// ---- コマンド本体 ----
static bool PickFolder(HWND owner, const std::wstring& title, std::wstring& out) {
    IFileOpenDialog* d = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d));
    if (FAILED(hr)) {
        MessageBoxW(owner, L"フォルダ選択ダイアログを開けませんでした。", kTitle, MB_ICONERROR);
        return false;
    }
    static const GUID kState = {0x5b0f7a52, 0x3c0e, 0x4d5b, {0x9a, 0x41, 0x6e, 0x2d, 0x18, 0xc7, 0x90, 0x3f}};
    DWORD o = 0;
    d->SetClientGuid(kState); // 前回の出力先を覚える
    d->GetOptions(&o);
    d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    d->SetTitle(title.c_str());
    d->SetOkButtonLabel(L"ここに出力");
    bool ok = false;
    IShellItem* it = nullptr;
    if (SUCCEEDED(d->Show(owner)) && SUCCEEDED(d->GetResult(&it))) {
        PWSTR p = nullptr;
        if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) { out = p; CoTaskMemFree(p); ok = true; }
        it->Release();
    }
    d->Release();
    return ok;
}

static void DoExport(HWND owner) {
    // API の戻り値はコールバック中に無効化されうるので、すぐに複製する
    LPCSTR z = api.GetCurrentFolder();
    std::string id = z ? z : "";
    z = api.GetDataFolder();
    std::wstring data = FromAnsi(z);
    while (!id.empty() && id.back() == '\\' && !IsDBCSLeadByte(id.size() > 1 ? id[id.size() - 2] : 0)) id.pop_back();
    while (!data.empty() && data.back() == L'\\') data.pop_back();
    std::wstring wid = FromAnsi(id.c_str());
    if (wid.empty() || data.empty()) {
        MessageBoxW(owner, L"エキスポートするフォルダを選択してください。", kTitle, MB_ICONINFORMATION);
        return;
    }
    if (wid.size() > 4 && !_wcsicmp(wid.c_str() + wid.size() - 4, L".ini")) {
        MessageBoxW(owner, L"IMAP のリモートフォルダには対応していません。\nローカルのフォルダを選択してください。", kTitle, MB_ICONINFORMATION);
        return;
    }
    Session s;
    s.opt.srcRoot = data + L"\\" + wid;
    DWORD at = GetFileAttributesW((L"\\\\?\\" + s.opt.srcRoot).c_str());
    if (s.opt.srcRoot.compare(0, 2, L"\\\\") == 0) at = GetFileAttributesW(s.opt.srcRoot.c_str());
    if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) {
        MessageBoxW(owner, (L"メールフォルダが見つかりません:\n" + s.opt.srcRoot).c_str(), kTitle, MB_ICONERROR);
        return;
    }

    size_t sl = wid.find(L'\\');
    std::wstring mbox = wid.substr(0, sl);
    std::string mboxA = id.substr(0, id.find('\\')); // メールボックス ID は英数字のみ
    // システムフォルダは Becky! 上の表示名で出力する
    static const struct { const char* path; const wchar_t* fallback; } sys[] = {
        {"!!!!Inbox", L"受信箱"}, {"!!!!Outbox", L"送信箱"}, {"!!!!Outbox\\!!!Sent", L"送信済み"},
        {"!!!!Outbox\\!!!Draft", L"草稿"}, {"!!!!Outbox\\!!!XReminder", L"リマインダー"},
        {"!!!!Agents", L"エージェント"}, {"!Trash", L"ごみ箱"}};
    for (auto& e : sys) {
        const char* leaf = strrchr(e.path, '\\');
        std::wstring n = DisplayName(mboxA + "\\" + e.path + "\\"), key = FromAnsi(leaf ? leaf + 1 : e.path);
        if (n.empty() || n.find(key) != std::wstring::npos) n = e.fallback;
        CharLowerW(&key[0]);
        s.opt.systemNames[key] = n;
    }
    if (sl == std::wstring::npos) {
        s.opt.rootName = MailboxName(s.opt.srcRoot);
        if (s.opt.rootName.empty()) s.opt.rootName = mbox;
    } else {
        std::wstring leaf = wid.substr(wid.rfind(L'\\') + 1), key = leaf;
        CharLowerW(&key[0]);
        auto it = s.opt.systemNames.find(key);
        s.opt.rootName = it != s.opt.systemNames.end() ? it->second : leaf;
    }

    if (!PickFolder(owner, L"「" + s.opt.rootName + L"」以下のメールの出力先を選択", s.opt.dstParent)) return;
    std::wstring a = s.opt.dstParent + L"\\", b = data + L"\\";
    if (a.size() >= b.size() && !_wcsnicmp(a.c_str(), b.c_str(), b.size())) {
        MessageBoxW(owner, L"Becky! のメールデータフォルダの中には出力できません。\n別の場所を選択してください。", kTitle, MB_ICONWARNING);
        return;
    }
    DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_PROGRESS), owner, ProgressProc, (LPARAM)&s);
    if (s.thread) CloseHandle(s.thread);
}

static void CALLBACK OnExportCommand(HWND hWnd, LPARAM) {
    if (g_running) return;
    g_running = true;
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX ic = {sizeof ic, ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&ic);
    HWND owner = hWnd ? GetAncestor(hWnd, GA_ROOT) : nullptr;
    try {
        DoExport(owner);
    } catch (const std::exception&) {
        MessageBoxW(owner, L"メモリ不足などのため処理できませんでした。", kTitle, MB_ICONERROR);
    }
    if (SUCCEEDED(co)) CoUninitialize();
    g_running = false;
}

// ---- Becky! から呼ばれる関数 ----
extern "C" int WINAPI BKC_OnMenuInit(HWND, HMENU menu, int type) {
    if (type == BKC_MENU_TREEVIEW && InitApi()) {
        UINT id = api.RegisterCommand("Export folder tree as .eml files", BKC_MENU_TREEVIEW, OnExportCommand);
        if (id) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, id, L"フォルダツリーをエキスポート(.eml)...");
        }
    }
    return 0;
}

extern "C" int WINAPI BKC_OnExit() { return g_running ? -1 : 0; } // 処理中は終了させない

extern "C" int WINAPI BKC_OnPlugInInfo(BKPLUGININFO* p) {
    strcpy_s(p->szPlugInName, PLUGIN_NAME);
    strcpy_s(p->szVendor, "ExportTree");
    strcpy_s(p->szVersion, PLUGIN_VERSION);
    WideCharToMultiByte(CP_ACP, 0, L"フォルダツリーを .eml 形式で一括エキスポートします。", -1, p->szDescription, sizeof p->szDescription, nullptr, nullptr);
    return 0;
}

extern "C" int WINAPI BKC_OnPlugInSetup(HWND hWnd) {
    MessageBoxW(hWnd, L"ExportTree " TEXT(PLUGIN_VERSION) L"\n\nフォルダツリーの右クリックメニュー\n「フォルダツリーをエキスポート(.eml)...」から実行します。\n設定項目はありません。", kTitle, MB_ICONINFORMATION);
    return 1;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, void*) {
    if (why == DLL_PROCESS_ATTACH) { g_inst = h; DisableThreadLibraryCalls(h); }
    return TRUE;
}
