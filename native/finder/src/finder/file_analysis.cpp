#include <windows.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

extern "C" unsigned finder_analyze(unsigned, const wchar_t*, size_t, const wchar_t*, size_t, uintptr_t,
                                   void (*)(uintptr_t, const wchar_t*, size_t), bool (*)(uintptr_t));
namespace {
const wchar_t* titles[]{L"查找重复文件", L"比较文件夹", L"SHA-256 校验值", L"MD5 校验值", L"SHA-1 校验值",
                       L"SHA-224 校验值", L"SHA-384 校验值", L"SHA-512 校验值", L"比较文件内容"};
struct Scan {
    unsigned mode;
    std::wstring path, other, pending;
    std::mutex mutex;
    std::atomic<bool> cancelled{false};
    std::atomic<int> result{-1};
    std::thread worker;
};
void Append(uintptr_t context, const wchar_t* text, size_t length) {
    auto& scan = *reinterpret_cast<Scan*>(context);
    std::lock_guard guard(scan.mutex);
    scan.pending.append(text, length);
    scan.pending += L"\r\n";
}
bool Cancelled(uintptr_t context) { return reinterpret_cast<Scan*>(context)->cancelled.load(); }
INT_PTR CALLBACK Dialog(HWND dialog, UINT message, WPARAM wp, LPARAM lp) {
    auto* scan = reinterpret_cast<Scan*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
        scan = reinterpret_cast<Scan*>(lp);
        SetWindowLongPtrW(dialog, DWLP_USER, lp);
        SetWindowTextW(dialog, titles[scan->mode - 1]);
        SendDlgItemMessageW(dialog, 111, EM_SETLIMITTEXT, 0x7ffffffe, 0);
        scan->worker = std::thread([scan] {
            scan->result = finder_analyze(scan->mode, scan->path.c_str(), scan->path.size(),
                scan->other.c_str(), scan->other.size(), reinterpret_cast<uintptr_t>(scan), Append, Cancelled);
        });
        SetTimer(dialog, 1, 100, nullptr);
        return TRUE;
    }
    if (!scan) return FALSE;
    if (message == WM_TIMER) {
        const int result = scan->result.load();
        std::wstring lines;
        { std::lock_guard guard(scan->mutex); lines.swap(scan->pending); }
        if (!lines.empty()) {
            SendDlgItemMessageW(dialog, 111, EM_SETSEL, -1, -1);
            SendDlgItemMessageW(dialog, 111, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(lines.c_str()));
        }
        if (result >= 0) {
            KillTimer(dialog, 1);
            scan->worker.join();
            if (scan->cancelled) { EndDialog(dialog, IDCANCEL); return TRUE; }
            const bool empty = GetWindowTextLengthW(GetDlgItem(dialog, 111)) == 0;
            const wchar_t* status = result ? L"扫描中断，详情见上方" : empty && scan->mode == 2 ? L"文件内容一致"
                : empty && scan->mode == 1 ? L"未发现重复文件" : L"已完成";
            SetDlgItemTextW(dialog, 112, status);
            SetDlgItemTextW(dialog, IDCANCEL, L"关闭");
        }
        return TRUE;
    }
    if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wp) == IDCANCEL)) {
        if (!scan->worker.joinable()) EndDialog(dialog, IDCANCEL);
        else { scan->cancelled = true; SetDlgItemTextW(dialog, 112, L"正在取消…"); }
        return TRUE;
    }
    return FALSE;
}
}
void AnalyzeFiles(HWND owner, unsigned mode, const std::wstring& path, const std::wstring& other) {
    Scan scan{mode, path, other};
    DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(202), owner, Dialog, reinterpret_cast<LPARAM>(&scan));
}
