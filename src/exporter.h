// Becky! メールフォルダのエキスポート処理本体（Becky! の API には依存しない）
#pragma once
#include <windows.h>
#include <atomic>
#include <functional>
#include <map>
#include <string>

struct ExportOptions {
    std::wstring srcRoot;   // 起点フォルダの実パス（末尾の \ なし）
    std::wstring dstParent; // 出力先として選ばれたフォルダ
    std::wstring rootName;  // 出力先に作る起点フォルダの名前
    std::map<std::wstring, std::wstring> systemNames; // "!!!!inbox" など（小文字） -> 表示名
    // 空き容量が不足しそうな場合の問い合わせ。true なら続行
    std::function<bool(ULONGLONG need, ULONGLONG avail)> confirmSpace;
};

enum class ExportResult { Running, Completed, Cancelled, Failed };

struct ExportProgress {
    std::atomic<bool> cancel{false};
    std::atomic<bool> scanning{true};
    std::atomic<ExportResult> result{ExportResult::Running};
    std::atomic<unsigned> foldersTotal{0}, foldersDone{0};
    std::atomic<unsigned> mailsTotal{0};
    std::atomic<unsigned> mailsWritten{0};  // 出力できた件数
    std::atomic<unsigned> mailsFailed{0};   // 読めずに飛ばした件数
    std::atomic<unsigned> mailsSkipped{0};  // 実体が別フォルダにある参照項目・処理中に移動された項目
    std::atomic<unsigned> warnings{0};      // 出力はしたが注意が必要（添付の欠落など）
    std::atomic<ULONGLONG> bytesTotal{0}, bytesDone{0};

    ExportProgress() { InitializeCriticalSection(&cs_); }
    ~ExportProgress() { DeleteCriticalSection(&cs_); }
    ExportProgress(const ExportProgress&) = delete;
    ExportProgress& operator=(const ExportProgress&) = delete;

    void setFolder(const std::wstring& s) { set(folder_, s); }
    void setMessage(const std::wstring& s) { set(message_, s); }
    void setOutput(const std::wstring& s) { set(output_, s); }
    std::wstring folder() { return get(folder_); }
    std::wstring message() { return get(message_); }  // Failed の理由
    std::wstring output() { return get(output_); }    // 実際に作成した出力フォルダ

private:
    void set(std::wstring& d, const std::wstring& s) {
        EnterCriticalSection(&cs_); d = s; LeaveCriticalSection(&cs_);
    }
    std::wstring get(const std::wstring& s) {
        EnterCriticalSection(&cs_); std::wstring r = s; LeaveCriticalSection(&cs_); return r;
    }
    CRITICAL_SECTION cs_;
    std::wstring folder_, message_, output_;
};

extern const wchar_t* const kLogFileName;

// ワーカースレッドで呼ぶ。例外は投げず、結果は progress.result に入る。
void RunExport(const ExportOptions& opt, ExportProgress& progress);

std::wstring FromAnsi(const char* s, int len = -1);
