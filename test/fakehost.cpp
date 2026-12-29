// Becky! の代わりに DLL を読み込む検証用ホスト: fakehost <dll> <データフォルダ> <フォルダID>
#include <windows.h>
#include <cstdio>
#include <string>
static std::string g_data, g_id; static void(CALLBACK* g_cb)(HWND, LPARAM); static HMODULE g_dll;
extern "C" {
UINT WINAPI BKA_RegisterCommand(LPCSTR, int, void(CALLBACK* cb)(HWND, LPARAM)) { g_cb = cb; return 40001; }
LPCSTR WINAPI BKA_GetDataFolder() { return g_data.c_str(); }
LPCSTR WINAPI BKA_GetCurrentFolder() { return g_id.c_str(); }
LPCSTR WINAPI BKA_GetFolderDisplayName(LPCSTR id) { return strstr(id, "Inbox") ? "[Mailbox1]Inbox" : ""; }
}
static LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_COMMAND && LOWORD(w) == 40001) { g_cb(h, 40001); printf("command returned\n"); fflush(stdout); DestroyWindow(h); return 0; }
    if (m == WM_DESTROY) PostQuitMessage(0);
    return DefWindowProcA(h, m, w, l);
}
int main(int c, char** v) {
    if (c < 4) return 2;
    g_data = v[2]; g_id = v[3];
    g_dll = LoadLibraryA(v[1]);
    if (!g_dll) { printf("load failed %lu\n", GetLastError()); return 1; }
    char info[80 * 3 + 256 + 16]; memset(info, 0x55, sizeof info);
    ((int(WINAPI*)(void*))GetProcAddress(g_dll, "BKC_OnPlugInInfo"))(info);
    printf("plugin=%s version=%s guard=%d\n", info, info + 160, info[80 * 3 + 256] == 0x55);
    WNDCLASSA wc = {}; wc.lpfnWndProc = WP; wc.lpszClassName = "FakeBecky"; wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    RegisterClassA(&wc);
    HWND h = CreateWindowA("FakeBecky", "FakeBecky", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 900, 600, 0, 0, 0, 0);
    HMENU m = CreatePopupMenu();
    auto init = (int(WINAPI*)(HWND, HMENU, int))GetProcAddress(g_dll, "BKC_OnMenuInit");
    init(h, m, 0); printf("items after MAIN=%d\n", GetMenuItemCount(m));
    init(h, m, 2); printf("items after TREEVIEW=%d id=%u\n", GetMenuItemCount(m), GetMenuItemID(m, 1)); fflush(stdout);
    PostMessageA(h, WM_COMMAND, 40001, 0);
    MSG g; while (GetMessageA(&g, 0, 0, 0) > 0) { TranslateMessage(&g); DispatchMessageA(&g); }
    return 0;
}
