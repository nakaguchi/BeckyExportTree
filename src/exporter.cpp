// Becky! 2 の保存形式（実データで確認した内容）
//  Folder.idx : 1 行目はバージョン。以降 1 行 1 メール、0x01 区切り。
//      [0] bmf 内オフセット(hex)  [1] メール ID(hex)  [2] bmf ファイル名(拡張子なし)
//      [6] Message-ID  [8] 送信日時  [9][10] 受信・保存日時 (hex, time_t)
//      [11] サイズ(hex, 分離された添付を含む)  [17] 参照元フォルダ ID
//  *.bmf : メールの連結。各メールは "." だけの行で終わり、行頭の "." は ".." になっている。
//  #Attach : 大きな添付は別ファイルに分離され、本文側には
//      "X-Becky-Include: <相対パス>" ヘッダだけが残る。ファイルの中身はエンコード済みテキスト。
#include "exporter.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

const wchar_t* const kLogFileName = L"_ExportTree.log";

namespace {

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE x) : h(x) {}
    ~Handle() { close(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    bool ok() const { return h != INVALID_HANDLE_VALUE; }
    void close() { if (ok()) { CloseHandle(h); h = INVALID_HANDLE_VALUE; } }
};

// 出力を続けられない致命的なエラー（ディスク不足など）
struct FatalError { std::wstring msg; };

std::wstring LongPath(const std::wstring& p) {
    if (p.compare(0, 4, L"\\\\?\\") == 0) return p;
    if (p.compare(0, 2, L"\\\\") == 0) return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

std::wstring Join(const std::wstring& a, const std::wstring& b) {
    return (!a.empty() && a.back() == L'\\') ? a + b : a + L"\\" + b;
}

std::wstring Lower(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(&s[0], (DWORD)s.size());
    return s;
}

std::wstring ErrorText(DWORD e) {
    wchar_t buf[512] = L"";
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, buf, 512, nullptr);
    std::wstring s = buf;
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r')) s.pop_back();
    return s + L" (" + std::to_wstring(e) + L")";
}

HANDLE OpenShared(const std::wstring& path, DWORD flags = 0) {
    // Becky! 側の読み書きを妨げない共有モードで開く
    return CreateFileW(LongPath(path).c_str(), GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, OPEN_EXISTING, flags, nullptr);
}

bool Exists(const std::wstring& path) {
    return GetFileAttributesW(LongPath(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

struct Stamp {
    ULONGLONG size = 0, time = 0, id = 0;
    bool operator==(const Stamp& o) const { return size == o.size && time == o.time && id == o.id; }
};

bool GetStamp(const std::wstring& path, Stamp& s) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(LongPath(path).c_str(), GetFileExInfoStandard, &d)) return false;
    s.size = (ULONGLONG)d.nFileSizeHigh << 32 | d.nFileSizeLow;
    s.time = (ULONGLONG)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime;
    return true;
}

bool GetStamp(HANDLE h, Stamp& s) {
    BY_HANDLE_FILE_INFORMATION d;
    if (!GetFileInformationByHandle(h, &d)) return false;
    s.size = (ULONGLONG)d.nFileSizeHigh << 32 | d.nFileSizeLow;
    s.time = (ULONGLONG)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime;
    s.id = (ULONGLONG)d.nFileIndexHigh << 32 | d.nFileIndexLow;
    return true;
}

ULONGLONG Hash(const char* b, const char* e, ULONGLONG h = 14695981039346656037ULL) {
    for (; b < e; ++b) h = (h ^ (unsigned char)*b) * 1099511628211ULL;
    return h;
}

// ---------------------------------------------------------------- Folder.idx

struct Record {
    ULONGLONG offset;
    ULONGLONG key;    // メール ID + Message-ID のハッシュ
    ULONGLONG mid;    // Message-ID のハッシュ
    unsigned size;
    unsigned date;    // 0 = 不明
    unsigned bmf;     // Index::bmfNames の番号
    bool reference;   // 実体が別フォルダにある項目
};

struct Index {
    std::vector<Record> recs;
    std::vector<std::string> bmfNames;
    unsigned badLines = 0;
};

bool ParseHex(const char* b, const char* e, ULONGLONG& v) {
    if (b == e || e - b > 16) return false;
    v = 0;
    for (; b < e; ++b) {
        int c = (unsigned char)*b;
        if (c >= '0' && c <= '9') c -= '0';
        else if ((c | 32) >= 'a' && (c | 32) <= 'f') c = (c | 32) - 'a' + 10;
        else return false;
        v = v << 4 | (unsigned)c;
    }
    return true;
}

// 行単位に読むので、索引が大きくてもメモリを使わない
class LineReader {
public:
    LineReader(HANDLE h, size_t cap) : h_(h), buf_(cap) {}

    // ファイルを開き直したときに呼ぶ。keep = 内容が前回と同じなので読み込み済みデータを使える
    void attach(HANDLE h, bool keep) {
        h_ = h;
        if (!keep) base_ = pos_ = end_ = 0;
        needSeek_ = true;
    }
    void seek(ULONGLONG off) {
        err_ = 0;
        // 読み込み済みの範囲内なら読み直さない（連続したメールではほとんどがこれに当たる）
        if (off >= base_ && off < base_ + end_) { pos_ = (size_t)(off - base_); eof_ = false; return; }
        LARGE_INTEGER li; li.QuadPart = (LONGLONG)off;
        eof_ = !SetFilePointerEx(h_, li, nullptr, FILE_BEGIN);
        if (eof_) err_ = GetLastError();
        base_ = off;
        pos_ = end_ = 0;
        needSeek_ = false;
    }
    // 改行までを返す（改行を含む）。バッファより長い行は分割され full=false になる。
    bool next(const char*& p, size_t& n, bool& full) {
        for (;;) {
            const char* s = buf_.data() + pos_;
            size_t avail = end_ - pos_;
            const char* nl = avail ? (const char*)memchr(s, '\n', avail) : nullptr;
            if (nl) { n = nl - s + 1; full = true; break; }
            if (avail == buf_.size() || (eof_ && avail)) { n = avail; full = false; break; }
            if (eof_) return false;
            if (pos_) { memmove(buf_.data(), s, avail); base_ += pos_; pos_ = 0; end_ = avail; }
            DWORD got = 0;
            if (needSeek_) {
                LARGE_INTEGER li; li.QuadPart = (LONGLONG)(base_ + end_);
                SetFilePointerEx(h_, li, nullptr, FILE_BEGIN);
                needSeek_ = false;
            }
            if (!ReadFile(h_, buf_.data() + end_, (DWORD)(buf_.size() - end_), &got, nullptr)) err_ = GetLastError();
            if (!got) eof_ = true;
            end_ += got;
        }
        p = buf_.data() + pos_;
        pos_ += n;
        return true;
    }
    DWORD error() const { return err_; }

private:
    HANDLE h_;
    std::vector<char> buf_;
    ULONGLONG base_ = 0; // buf_ 先頭のファイル上の位置
    size_t pos_ = 0, end_ = 0;
    bool eof_ = false, needSeek_ = false;
    DWORD err_ = 0;
};

bool LoadIndex(const std::wstring& path, Index& idx, DWORD& err) {
    Handle f(OpenShared(path, FILE_FLAG_SEQUENTIAL_SCAN));
    if (!f.ok()) { err = GetLastError(); return false; }
    LineReader rd(f.h, 1 << 20);
    rd.seek(0);
    std::unordered_map<std::string, unsigned> names;
    const char* p; size_t n; bool full, first = true, cont = false;
    while (rd.next(p, n, full)) {
        bool skip = cont; cont = !full;
        if (first) { first = false; continue; }
        if (skip) continue; // 長すぎる行の続き（必要な列は先頭側にある）
        while (n && (p[n - 1] == '\n' || p[n - 1] == '\r')) --n;
        if (!n) continue;
        const char *b[18] = {}, *e[18] = {};
        int cols = 0;
        for (const char *s = p, *end = p + n; cols < 18;) {
            const char* q = (const char*)memchr(s, 1, end - s);
            b[cols] = s; e[cols] = q ? q : end; ++cols;
            if (!q) break;
            s = q + 1;
        }
        ULONGLONG off, id, d = 0, size = 0;
        if (cols < 12 || !ParseHex(b[0], e[0], off) || !ParseHex(b[1], e[1], id) || b[2] == e[2]) {
            ++idx.badLines; continue;
        }
        for (int c = 8; c <= 10 && !d; ++c)
            if (!ParseHex(b[c], e[c], d) || d > 0xffffffffULL) d = 0;
        ParseHex(b[11], e[11], size);
        ULONGLONG mid = Hash(b[6], e[6]), h = (mid ^ id) * 1099511628211ULL;
        auto it = names.emplace(std::string(b[2], e[2]), (unsigned)idx.bmfNames.size());
        if (it.second) idx.bmfNames.push_back(it.first->first);
        idx.recs.push_back({off, h, mid, (unsigned)size, (unsigned)d, it.first->second, cols > 17 && b[17] != e[17]});
    }
    err = rd.error();
    return err == 0;
}

// ---------------------------------------------------------------- 出力

class MailWriter {
public:
    MailWriter() : buf_(1 << 20) {}

    void open(const std::wstring& path) {
        path_ = path; used_ = 0; written_ = 0;
        // CREATE_NEW: 既存ファイルは決して上書きしない
        f_.h = CreateFileW(LongPath(path).c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_READ, nullptr,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (!f_.ok()) fail(L"ファイルを作成できません");
    }
    void write(const char* p, size_t n) {
        while (n) {
            size_t k = (std::min)(n, buf_.size() - used_);
            memcpy(buf_.data() + used_, p, k);
            used_ += k; p += k; n -= k;
            if (used_ == buf_.size()) flush();
        }
    }
    void finish(unsigned date) {
        flush();
        if (date) {
            ULONGLONG t = (ULONGLONG)date * 10000000ULL + 116444736000000000ULL;
            FILETIME ft = {(DWORD)t, (DWORD)(t >> 32)};
            SetFileTime(f_.h, &ft, &ft, &ft);
        }
        f_.close();
    }
    // 書きかけの 1 通だけを取り除く
    void discard() {
        if (!f_.ok()) return;
        FILE_DISPOSITION_INFO di = {TRUE};
        SetFileInformationByHandle(f_.h, FileDispositionInfo, &di, sizeof di);
        f_.close();
    }
    ULONGLONG size() const { return written_ + used_; }

private:
    void flush() {
        DWORD w = 0;
        if (used_ && (!WriteFile(f_.h, buf_.data(), (DWORD)used_, &w, nullptr) || w != used_))
            fail(L"ファイルに書き込めません");
        written_ += used_; used_ = 0;
    }
    [[noreturn]] void fail(const wchar_t* what) {
        DWORD e = GetLastError();
        discard();
        throw FatalError{std::wstring(what) + L": " + path_ + L"\n" + ErrorText(e)};
    }
    std::vector<char> buf_;
    size_t used_ = 0;
    ULONGLONG written_ = 0;
    Handle f_;
    std::wstring path_;
};

class Log {
public:
    void open(const std::wstring& path) {
        f_.h = CreateFileW(LongPath(path).c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, 0, nullptr);
        if (!f_.ok()) throw FatalError{L"ログファイルを作成できません: " + path + L"\n" + ErrorText(GetLastError())};
        DWORD w; WriteFile(f_.h, "\xEF\xBB\xBF", 3, &w, nullptr);
    }
    void line(const std::wstring& s) {
        if (!f_.ok()) return;
        int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
        std::string u(n, 0);
        if (n) WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &u[0], n, nullptr, nullptr);
        u += "\r\n";
        DWORD w; WriteFile(f_.h, u.data(), (DWORD)u.size(), &w, nullptr);
    }
private:
    Handle f_;
};

std::wstring Now() {
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t b[32];
    swprintf_s(b, L"%04d-%02d-%02d %02d:%02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return b;
}

// ---------------------------------------------------------------- 本体

struct Folder { std::wstring src, rel; bool hasIndex; };

class Exporter {
public:
    Exporter(const ExportOptions& o, ExportProgress& p) : opt_(o), pr_(p) {}

    void run() {
        std::vector<Folder> folders;
        collect(opt_.srcRoot, L"", 0, folders);
        if (folders.empty()) throw FatalError{L"エキスポートできるメールフォルダが見つかりません:\n" + opt_.srcRoot};
        pr_.foldersTotal = (unsigned)folders.size();
        scan(folders);
        if (pr_.cancel) return;
        checkSpace();
        if (pr_.cancel) return;
        createRoot();
        log_.line(L"ExportTree ログ  開始 " + Now());
        log_.line(L"元: " + opt_.srcRoot);
        log_.line(L"先: " + root_);
        log_.line(L"対象: " + std::to_wstring(pr_.mailsTotal) + L" 通 / " + std::to_wstring(folders.size()) + L" フォルダ");
        log_.line(L"");
        pr_.scanning = false;
        try {
            for (auto& f : folders) {
                if (pr_.cancel) break;
                exportFolder(f);
                if (!pr_.cancel) ++pr_.foldersDone;
            }
        } catch (const FatalError& e) {
            log_.line(L"[中止] " + e.msg);
            summary();
            throw;
        }
        summary();
    }

private:
    void collect(const std::wstring& src, const std::wstring& rel, int depth, std::vector<Folder>& out) {
        if (depth > 100 || pr_.cancel) return;
        bool idx = Exists(Join(src, L"Folder.idx"));
        if (idx || Exists(Join(src, L"Folder.ini"))) out.push_back({src, rel, idx});
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(LongPath(Join(src, L"*")).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        std::vector<std::wstring> subs;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            if (!_wcsicmp(n.c_str(), L"#Attach") || !_wcsicmp(n.c_str(), L"#Memo") || !_wcsicmp(n.c_str(), L"#Tml")) continue;
            subs.push_back(n);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        std::vector<std::wstring> used;
        for (int pass = 0; pass < 2; ++pass) // 通常フォルダの名前を優先し、システムフォルダ側で重複を避ける
            for (auto& n : subs) {
                auto it = opt_.systemNames.find(Lower(n));
                bool sys = it != opt_.systemNames.end();
                if (sys != (pass == 1)) continue;
                std::wstring name = sys ? it->second : n, base = name;
                for (int k = 2; std::find(used.begin(), used.end(), Lower(name)) != used.end(); ++k)
                    name = base + L" (" + std::to_wstring(k) + L")";
                used.push_back(Lower(name));
                collect(Join(src, n), rel.empty() ? name : Join(rel, name), depth + 1, out);
            }
    }

    void scan(const std::vector<Folder>& folders) {
        for (auto& f : folders) {
            if (pr_.cancel) return;
            if (!f.hasIndex) continue;
            pr_.setFolder(label(f));
            Index idx; DWORD err = 0;
            LoadIndex(Join(f.src, L"Folder.idx"), idx, err); // エラーは出力時に改めて報告
            ULONGLONG b = 0;
            for (auto& r : idx.recs) b += r.size;
            pr_.mailsTotal += (unsigned)idx.recs.size();
            pr_.bytesTotal += b;
        }
    }

    void checkSpace() {
        ULARGE_INTEGER avail;
        if (!GetDiskFreeSpaceExW(opt_.dstParent.c_str(), &avail, nullptr, nullptr)) return;
        ULONGLONG need = pr_.bytesTotal + (ULONGLONG)pr_.mailsTotal * 3072; // クラスタの端数と管理領域
        if (need > avail.QuadPart && opt_.confirmSpace && !opt_.confirmSpace(need, avail.QuadPart)) pr_.cancel = true;
    }

    void createRoot() {
        for (int k = 1; k < 10000; ++k) {
            root_ = Join(opt_.dstParent, opt_.rootName);
            if (k > 1) root_ += L" (" + std::to_wstring(k) + L")";
            if (CreateDirectoryW(LongPath(root_).c_str(), nullptr)) {
                pr_.setOutput(root_);
                log_.open(Join(root_, kLogFileName));
                return;
            }
            DWORD e = GetLastError();
            if (e != ERROR_ALREADY_EXISTS)
                throw FatalError{L"出力フォルダを作成できません: " + root_ + L"\n" + ErrorText(e)};
        }
        throw FatalError{L"出力フォルダを作成できません: " + root_};
    }

    void makeDirs(const std::wstring& rel) {
        for (size_t i = 0; i < rel.size();) {
            size_t j = rel.find(L'\\', i);
            if (j == std::wstring::npos) j = rel.size();
            std::wstring p = Join(root_, rel.substr(0, j));
            if (!CreateDirectoryW(LongPath(p).c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
                throw FatalError{L"フォルダを作成できません: " + p + L"\n" + ErrorText(GetLastError())};
            i = j + 1;
        }
    }

    std::wstring label(const Folder& f) const {
        return f.rel.empty() ? opt_.rootName : opt_.rootName + L"\\" + f.rel;
    }

    void exportFolder(const Folder& f) {
        pr_.setFolder(label(f));
        makeDirs(f.rel);
        if (!f.hasIndex) return;
        const std::wstring dst = f.rel.empty() ? root_ : Join(root_, f.rel);
        const std::wstring idxPath = Join(f.src, L"Folder.idx");
        Index idx; DWORD err = 0; Stamp stamp;
        GetStamp(idxPath, stamp);
        if (!LoadIndex(idxPath, idx, err)) {
            ++pr_.mailsFailed;
            log_.line(L"[エラー] 索引を読めません: " + idxPath + L"  " + ErrorText(err));
        }
        if (idx.badLines) {
            pr_.mailsFailed += idx.badLines;
            log_.line(L"[エラー] 索引に解釈できない行が " + std::to_wstring(idx.badLines) + L" 行あります: " + idxPath);
        }
        std::stable_sort(idx.recs.begin(), idx.recs.end(), [](const Record& a, const Record& b) { return a.date < b.date; });

        // 索引が処理中に更新された場合に、新しい位置を引くための表
        std::unique_ptr<Index> cur;
        std::unordered_map<ULONGLONG, const Record*> pos;
        ULONGLONG lastCheck = GetTickCount64();
        unsigned number = 0, waits = 0;
        cacheClear();
        for (const Record& r0 : idx.recs) {
            if (pr_.cancel) break;
            if (GetTickCount64() - lastCheck > 300) {
                lastCheck = GetTickCount64();
                Stamp s;
                if (GetStamp(idxPath, s) && !(s == stamp)) reload(idxPath, s, stamp, cur, pos);
            }
            wchar_t name[32];
            swprintf_s(name, L"m%06u.eml", number);
            Outcome res = Outcome::Failed;
            for (int retry = 0;; ++retry) {
                Record r = r0;
                const Index* names = &idx;
                if (cur) {
                    auto it = pos.find(r0.key);
                    if (it == pos.end()) {
                        log_.line(L"[対象外] 処理中に移動または削除されました: " + where(f, idx, r0));
                        res = Outcome::Skipped;
                        break;
                    }
                    r = *it->second; names = cur.get();
                }
                // 本文ファイルが索引より新しい = Becky! がフォルダを書き換えている最中かもしれない
                res = exportMail(f, *names, r, Join(dst, name), stamp.time, retry == 0 && waits < 20);
                if (res != Outcome::Stale) break;
                ++waits;
                for (int i = 0; i < 20 && !pr_.cancel; ++i) {
                    Stamp s;
                    if (GetStamp(idxPath, s) && !(s == stamp) && reload(idxPath, s, stamp, cur, pos)) break;
                    Sleep(100);
                }
                cacheClear();
            }
            if (res == Outcome::Written) { ++number; ++pr_.mailsWritten; }
            else if (res == Outcome::Skipped) ++pr_.mailsSkipped;
            else ++pr_.mailsFailed;
            pr_.bytesDone += r0.size;
        }
        cacheClear();
    }

    bool reload(const std::wstring& path, const Stamp& s, Stamp& stamp, std::unique_ptr<Index>& cur,
                std::unordered_map<ULONGLONG, const Record*>& pos) {
        auto n = std::make_unique<Index>();
        DWORD err;
        Stamp after;
        if (!LoadIndex(path, *n, err) || !GetStamp(path, after) || !(after == s)) return false; // 書き込み途中。次回再試行
        pos.clear();
        pos.reserve(n->recs.size());
        for (auto& r : n->recs) pos.emplace(r.key, &r);
        cur = std::move(n);
        stamp = s;
        cacheClear(); // bmf が作り直されている可能性がある
        return true;
    }

    std::wstring where(const Folder& f, const Index& idx, const Record& r) const {
        wchar_t b[40]; swprintf_s(b, L" @%llX", r.offset);
        return label(f) + L"\\" + FromAnsi(idx.bmfNames[r.bmf].c_str()) + L".bmf" + b;
    }

    enum class Outcome { Written, Failed, Skipped, Stale };

    // 1 通を出力する。読めない場合はログに残す。
    // 索引と本文が食い違い、かつ本文の方が新しければ Stale を返す（索引の更新を待って再試行する）。
    Outcome exportMail(const Folder& f, const Index& idx, const Record& r, const std::wstring& out,
                       ULONGLONG idxTime, bool mayRetry) {
        Handle file; // 1 通ごとに閉じて、Becky! によるフォルダの圧縮などを妨げない
        Stamp st;
        LineReader* rd = openBmf(f.src, idx.bmfNames[r.bmf], file, st);
        if (!rd) {
            DWORD e = GetLastError();
            if (r.reference && e == ERROR_FILE_NOT_FOUND) {
                log_.line(L"[対象外] 実体が別フォルダにある参照項目です: " + where(f, idx, r));
                return Outcome::Skipped;
            }
            if (mayRetry && e == ERROR_SHARING_VIOLATION) return Outcome::Stale;
            log_.line(L"[エラー] メールファイルを開けません: " + where(f, idx, r) + L"  " + ErrorText(e));
            return Outcome::Failed;
        }
        const bool newer = st.time > idxTime;
        const char* p = nullptr; size_t n = 0; bool full = false;
        // 直前が別メールの終端になっているかを確かめ、位置ずれによる誤出力を防ぐ
        bool ok = true;
        if (r.offset) {
            rd->seek(r.offset >= 3 ? r.offset - 3 : 0);
            ok = r.offset >= 3 && rd->next(p, n, full) && n == 3 && !memcmp(p + 1, "\r\n", 2);
            // 終端の "." が壊れていても、ヘッダらしい行で始まっていれば受け入れる
            if (ok && p[0] != '.') {
                ok = rd->next(p, n, full) && looksLikeHeader(p, n);
                rd->seek(r.offset);
            }
        } else rd->seek(0);
        if (!ok || !rd->next(p, n, full)) {
            if (mayRetry && newer) return Outcome::Stale;
            log_.line(L"[エラー] 索引の位置が本文と一致しません（Becky! でフォルダの修復が必要かもしれません）: " + where(f, idx, r));
            return Outcome::Failed;
        }
        out_.open(out);
        std::vector<std::wstring> notes;
        std::wstring include;          // 空行の後に挿入する分離添付の実パス
        bool lineStart = true, inHeader = true, dropFold = false, ended = false;
        do {
            if (lineStart) {
                size_t len = n;
                while (len && (p[len - 1] == '\r' || p[len - 1] == '\n')) --len;
                if (len == 1 && p[0] == '.') { ended = true; break; }
                if (len >= 2 && p[0] == '.' && p[1] == '.') { ++p; --n; --len; }
                if (dropFold && inHeader && len && (p[0] == ' ' || p[0] == '\t')) { lineStart = full; continue; }
                dropFold = false;
                if (len == 0) {
                    inHeader = false;
                    if (!include.empty()) {
                        out_.write("\r\n", 2);
                        insertAttachment(include, notes);
                        include.clear();
                        continue;
                    }
                } else if (newer && inHeader && startsWith(p, len, "Message-ID:") && !midMatches(p + 11, p + len, r.mid)) {
                    // 索引が指すものと違うメール。書き換え中でなければ索引側の表記ゆれとみなす
                    if (mayRetry) { out_.discard(); return Outcome::Stale; }
                    notes.push_back(L"Message-ID が索引と一致しません");
                } else if (inHeader && startsWith(p, len, "X-Becky-Status:")) {
                    dropFold = true; lineStart = full; continue; // Becky! 内部用のヘッダ
                } else if (full && startsWith(p, len, "X-Becky-Include:")) {
                    const char *s = p + 16, *e = p + len;
                    while (s < e && (*s == ' ' || *s == '\t')) ++s;
                    std::string path(s, e);
                    if (include.empty() && findAttachment(f, path, include, notes)) continue;
                }
            }
            out_.write(p, n);
            lineStart = full;
        } while (rd->next(p, n, full));
        if (!include.empty()) { out_.write("\r\n", 2); insertAttachment(include, notes); }
        if (rd->error()) {
            DWORD e = rd->error();
            out_.discard(); cacheClear();
            log_.line(L"[エラー] 読み取りに失敗しました: " + where(f, idx, r) + L"  " + ErrorText(e));
            return Outcome::Failed;
        }
        if (!ended) notes.push_back(L"メールの終端がありません（末尾が欠けている可能性）");
        if (!r.date) notes.push_back(L"送信日時が不明です");
        out_.finish(r.date);
        if (!notes.empty()) {
            ++pr_.warnings;
            for (auto& s : notes) log_.line(L"[警告] " + out.substr(root_.size() + 1) + L": " + s);
        }
        return Outcome::Written;
    }

    static bool midMatches(const char* b, const char* e, ULONGLONG mid) {
        while (b < e && (*b == ' ' || *b == '\t')) ++b;
        while (b < e && (e[-1] == ' ' || e[-1] == '\t')) --e;
        return b == e || Hash(b, e) == mid; // 空 = 次の行に折り返されている
    }

    static bool looksLikeHeader(const char* p, size_t n) {
        size_t i = 0;
        while (i < n && p[i] > 32 && p[i] < 127 && p[i] != ':') ++i;
        return i > 0 && i < n && p[i] == ':';
    }

    static bool startsWith(const char* p, size_t n, const char* key) {
        size_t k = strlen(key);
        return n >= k && !_strnicmp(p, key, k);
    }

    // #Attach の外を指すパスは受け付けない（細工されたメール対策）
    static bool safePath(const std::wstring& w) {
        if (w.empty() || w[0] == L'\\' || w[0] == L'/') return false;
        for (wchar_t c : w) if (c < 32 || wcschr(L":*?\"<>|/", c)) return false;
        return (L"\\" + w + L"\\").find(L"\\..\\") == std::wstring::npos;
    }

    static bool isFile(const std::wstring& p) {
        DWORD a = GetFileAttributesW(LongPath(p).c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    }

    bool findAttachment(const Folder& f, const std::string& path, std::wstring& found, std::vector<std::wstring>& notes) {
        std::wstring w = FromAnsi(path.c_str(), (int)path.size());
        if (safePath(w)) {
            std::wstring p = Join(Join(f.src, L"#Attach"), w);
            if (isFile(p)) { found = p; return true; }
            // Becky! は保存時にファイル名先頭の空白（全角を含む）を取り除くことがある
            size_t s = p.rfind(L'\\') + 1, e = s;
            while (e < p.size() && (p[e] == L' ' || p[e] == L'\x3000')) ++e;
            if (e > s && e < p.size()) {
                p.erase(s, e - s);
                if (isFile(p)) { found = p; return true; }
            }
        }
        notes.push_back(L"分離された添付ファイルが見つかりません（参照行をそのまま残しました）: " + w);
        return false;
    }

    void insertAttachment(const std::wstring& path, std::vector<std::wstring>& notes) {
        Handle h(OpenShared(path, FILE_FLAG_SEQUENTIAL_SCAN));
        if (copy_.empty()) copy_.resize(1 << 18);
        char last = '\n';
        bool ok = h.ok();
        for (DWORD got; ok;) {
            ok = ReadFile(h.h, copy_.data(), (DWORD)copy_.size(), &got, nullptr) != 0;
            if (!ok || !got) break;
            out_.write(copy_.data(), got);
            last = copy_[got - 1];
        }
        if (!ok) notes.push_back(L"添付ファイルを最後まで読めませんでした: " + path + L"  " + ErrorText(GetLastError()));
        if (last != '\n') out_.write("\r\n", 2);
    }

    // 直近に使った bmf の読み込み済みデータを残す（送信日時順だと複数の bmf を行き来するため）。
    // ファイル自体は毎回開き直し、変更されていればデータを捨てる。
    struct Buffered { std::string name; Stamp stamp; LineReader rd{INVALID_HANDLE_VALUE, 1 << 17}; ULONGLONG used = 0; };
    std::vector<std::unique_ptr<Buffered>> cache_;
    ULONGLONG tick_ = 0;
    void cacheClear() { cache_.clear(); }
    LineReader* openBmf(const std::wstring& dir, const std::string& name, Handle& file, Stamp& st) {
        file.h = OpenShared(Join(dir, FromAnsi(name.c_str()) + L".bmf"));
        if (!file.ok() || !GetStamp(file.h, st)) return nullptr;
        Buffered* c = nullptr;
        for (auto& o : cache_) if (o->name == name) c = o.get();
        if (!c) {
            if (cache_.size() >= 16)
                cache_.erase(std::min_element(cache_.begin(), cache_.end(), [](auto& x, auto& y) { return x->used < y->used; }));
            cache_.push_back(std::make_unique<Buffered>());
            c = cache_.back().get();
            c->name = name;
        }
        c->rd.attach(file.h, c->stamp == st);
        c->stamp = st;
        c->used = ++tick_;
        return &c->rd;
    }

    void summary() {
        log_.line(L"");
        log_.line((pr_.cancel ? L"中断 " : L"終了 ") + Now());
        log_.line(L"出力 " + std::to_wstring(pr_.mailsWritten) + L" 通 / 対象 " + std::to_wstring(pr_.mailsTotal) +
                  L" 通  エラー " + std::to_wstring(pr_.mailsFailed) + L"  警告 " + std::to_wstring(pr_.warnings) +
                  L"  対象外 " + std::to_wstring(pr_.mailsSkipped));
    }

    const ExportOptions& opt_;
    ExportProgress& pr_;
    std::wstring root_;
    Log log_;
    MailWriter out_;
    std::vector<char> copy_;
};

} // namespace

std::wstring FromAnsi(const char* s, int len) {
    if (!s) return L"";
    if (len < 0) len = (int)strlen(s);
    if (!len) return L"";
    int n = MultiByteToWideChar(CP_ACP, 0, s, len, nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_ACP, 0, s, len, &w[0], n);
    return w;
}

void RunExport(const ExportOptions& opt, ExportProgress& pr) {
    // 長時間の処理中にスリープしないようにする（画面の消灯は妨げない）
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    ExportResult res;
    try {
        Exporter(opt, pr).run();
        res = pr.cancel ? ExportResult::Cancelled : ExportResult::Completed;
    } catch (const FatalError& e) {
        pr.setMessage(e.msg);
        res = ExportResult::Failed;
    } catch (const std::exception& e) {
        pr.setMessage(L"内部エラー: " + FromAnsi(e.what()));
        res = ExportResult::Failed;
    }
    SetThreadExecutionState(ES_CONTINUOUS);
    pr.result = res;
}
