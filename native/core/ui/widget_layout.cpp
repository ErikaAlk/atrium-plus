// 小组件布局的持久化、失败重试和跨进程草稿恢复。
#include "ui/desktop_widgets.h"

#include "localization.h"
#include "log.h"
#include "settings.h"

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>

namespace atrium {
namespace {

namespace json = winrt::Windows::Data::Json;

std::wstring LayoutPath()
{
    const std::wstring path = SettingsPath();
    return path.substr(0, path.find_last_of(L'\\')) + L"\\widgets.json";
}

// 空字符串仅代表文件不存在。空文件、读取失败和解码失败都不允许覆盖。
std::optional<std::wstring> ReadCurrent(const std::wstring& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND)
            return std::wstring{};
        return std::nullopt;
    }
    if (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        return std::nullopt;
    auto text = ReadTextFile(path);
    if (text.empty())
        return std::nullopt;
    return text;
}

bool MatchesOriginal(const std::wstring& path, const std::wstring& expected)
{
    if (expected.empty())
        return ReadCurrent(path) == expected;
    // 比对期间禁止写入和改名。替换目标前必须释放读句柄。
    winrt::file_handle guard(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    return guard && ReadCurrent(path) == expected;
}

bool ReplaceUnchanged(const std::wstring& path, const std::wstring& expected, const std::wstring& text)
{
    GUID id{};
    wchar_t suffix[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, suffix, int(std::size(suffix))))
        return false;
    const std::wstring stage = path + L"." + suffix;
    if (!WriteTextFile(stage, text))
        return false;
    // 写完临时文件再比较，避免在磁盘写入期间覆盖其他程序已保存的内容。
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (expected.empty() ? 0 : MOVEFILE_REPLACE_EXISTING);
    if (MatchesOriginal(path, expected) && MoveFileExW(stage.c_str(), path.c_str(), flags))
        return true;
    DeleteFileW(stage.c_str());
    return false;
}

bool RetireDraft(const std::wstring& path, const std::wstring& expected)
{
    // 在同一个句柄上检查内容和标记删除，期间不允许写入、删除或改名。
    winrt::file_handle guard(CreateFileW(path.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    FILE_DISPOSITION_INFO info{TRUE};
    return guard && ReadCurrent(path) == expected && SetFileInformationByHandle(guard.get(), FileDispositionInfo, &info, sizeof(info));
}

} // namespace

std::optional<std::vector<WidgetPlacement>> ReadWidgetLayout(const std::wstring& path) { return WidgetLayoutStore(path).Load(); }

WidgetLayoutStore::WidgetLayoutStore() : WidgetLayoutStore(LayoutPath()) {}

bool WidgetLayoutStore::ReadDraft(const std::wstring& content)
{
    json::JsonObject data{nullptr};
    if (!json::JsonObject::TryParse(content, data) || data.Size() != 3)
        return false;
    for (const auto* field : {L"format", L"original", L"layout"})
        if (!data.HasKey(field) || data.GetNamedValue(field).ValueType() != json::JsonValueType::String)
            return false;
    if (data.GetNamedString(L"format") != L"Atrium.WidgetDraft.1")
        return false;
    const std::wstring layout(data.GetNamedString(L"layout"));
    // 写入成功后退出过早，可能只剩下清理草稿这一步。
    if (layout.empty() || (original_ != layout && original_ != std::wstring(data.GetNamedString(L"original"))) || !ParseWidgetLayout(layout))
        return false;
    draft_ = content;
    pending_ = layout;
    durable_ = true;
    return true;
}

std::optional<std::vector<WidgetPlacement>> WidgetLayoutStore::Load()
{
    if (Pending())
        return ParseWidgetLayout(pending_);
    loaded_ = false;
    const auto original = ReadCurrent(path_);
    const auto draft = ReadCurrent(draftPath_);
    if (!original || !draft)
        return std::nullopt;
    auto items = ParseWidgetLayout(*original);
    if (!items)
        return std::nullopt;
    original_ = *original;
    if (!draft->empty()) {
        if (!ReadDraft(*draft))
            return std::nullopt;
        items = ParseWidgetLayout(pending_);
    }
    loaded_ = true;
    return items;
}

bool WidgetLayoutStore::WriteDraft()
{
    if (!draft_.empty() && ReadCurrent(draftPath_) == std::wstring{})
        draft_.clear();
    json::JsonObject data;
    data.SetNamedValue(L"format", json::JsonValue::CreateStringValue(L"Atrium.WidgetDraft.1"));
    data.SetNamedValue(L"original", json::JsonValue::CreateStringValue(original_));
    data.SetNamedValue(L"layout", json::JsonValue::CreateStringValue(pending_));
    const std::wstring content(data.Stringify());
    if (!ReplaceUnchanged(draftPath_, draft_, content))
        return false;
    draft_ = content;
    durable_ = true;
    return true;
}

bool WidgetLayoutStore::Retry()
{
    if (!Pending())
        return true;
    if (durable_ && ReadCurrent(draftPath_) != draft_)
        durable_ = false;
    if (!durable_ && !WriteDraft())
        return false;
    if (original_ != pending_) {
        if (!ReplaceUnchanged(path_, original_, pending_))
            return false;
        original_ = pending_;
    }
    if (!RetireDraft(draftPath_, draft_))
        return false;
    draft_.clear();
    pending_.clear();
    durable_ = false;
    return true;
}

bool WidgetLayoutStore::Save(std::wstring layout)
{
    if (!loaded_ || layout.empty())
        return false;
    if (layout != pending_) {
        pending_ = std::move(layout);
        durable_ = false;
    }
    return Retry();
}

bool WidgetLayoutStore::SaveAddition(const std::wstring& layout)
{
    // 添加必须已经提交才可显示。失败的添加不能留在下一次重试的草稿中。
    if (!loaded_ || layout.empty() || !Retry() || ReadCurrent(draftPath_) != std::wstring{} || !ReplaceUnchanged(path_, original_, layout))
        return false;
    original_ = layout;
    return true;
}

bool DesktopWidgets::Load()
{
    auto layout = layout_.Load();
    if (!layout)
        return false;
    const auto grid = Grid();
    unplaced_.clear();
    for (auto& item : *layout) {
        auto& [kind, size, col, row, content] = item;
        if (Fits(grid, col, row, size, nullptr) || FreeCellNear(grid, float(col), float(row), size, nullptr, col, row))
            Create(std::move(item));
        else
            unplaced_.push_back(std::move(item));
    }
    layoutLoaded_ = true;
    RetrySave();
    Build(grid);
    return true;
}

void DesktopWidgets::ReportInvalidLayout()
{
    if (!enabled_ || layoutLoaded_)
        return;
    const std::wstring text = Tr(L"Could not read the widget layout. The original file was kept. Check the file, then turn Desktop Widgets off and on again.");
    MessageBoxW(host_, (text + L"\n\n" + layout_.Path() + L"\n" + layout_.DraftPath()).c_str(), L"Atrium Plus", MB_ICONWARNING);
}

void DesktopWidgets::SaveSoon()
{
    saveScheduled_ = true;
    if (!SetTimer(host_, kSaveTimer, kSaveMs, nullptr))
        Save();
}

void DesktopWidgets::Save()
{
    KillTimer(host_, kSaveTimer);
    saveScheduled_ = false;
    if (layoutLoaded_ && !layout_.Save(Serialize()))
        ReportSaveFailure();
}

void DesktopWidgets::RetrySave()
{
    if (saveScheduled_)
        Save();
    else if (!layout_.Retry())
        ReportSaveFailure();
}

void DesktopWidgets::ReportSaveFailure()
{
    Log(L"widgets: could not commit layout, draft persisted: %d", int(layout_.Durable()));
    if (!exiting_ && !prompting_ && !saveNotice_)
        saveNotice_ = PostMessageW(host_, kSaveFailed, 0, 0) != FALSE;
}

void DesktopWidgets::PromptRetry(bool exiting)
{
    saveNotice_ = false;
    if (prompting_ || exiting != exiting_)
        return;
    prompting_ = true;
    while (layout_.Pending()) {
        const wchar_t* text;
        if (layout_.Durable())
            text = Tr(L"Could not save the widget layout. A draft was kept. Check for file changes or close other programs, then retry.");
        else
            text = Tr(L"Could not save the widget layout or its draft. Retry before exiting or your changes will be lost.");
        const auto message = std::wstring(text) + L"\n\n" + layout_.Path() + L"\n" + layout_.DraftPath();
        if (MessageBoxW(host_, message.c_str(), L"Atrium Plus", MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY)
            break;
        RetrySave();
    }
    prompting_ = false;
}

void DesktopWidgets::PrepareForExit()
{
    if (std::exchange(exiting_, true))
        return;
    if (enabled_)
        SetEnabled(false);
    else
        RetrySave();
    if (layout_.Pending() && !layout_.Durable())
        PromptRetry(true);
}

} // namespace atrium
