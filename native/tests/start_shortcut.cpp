#include "log.h"
#include "shell/app_registration.h"
#include "win32_path.h"

#include <shlobj.h>
#include <winrt/base.h>

#include <filesystem>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;

namespace {

winrt::com_ptr<IShellLinkW> NewLink()
{
    winrt::com_ptr<IShellLinkW> link;
    winrt::check_hresult(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.put())));
    return link;
}

void SaveLink(const fs::path& file, const fs::path& exe, const wchar_t* arguments)
{
    const auto link = NewLink();
    winrt::check_hresult(link->SetPath(exe.c_str()));
    winrt::check_hresult(link->SetArguments(arguments));
    winrt::check_hresult(link.as<IPersistFile>()->Save(file.c_str(), TRUE));
}

bool Matches(const fs::path& file, const fs::path& exe, const wchar_t* arguments)
{
    auto link = NewLink();
    wchar_t path[MAX_PATH]{}, args[MAX_PATH]{};
    return SUCCEEDED(link.as<IPersistFile>()->Load(file.c_str(), STGM_READ)) && link->GetPath(path, MAX_PATH, nullptr, SLGP_RAWPATH) == S_OK &&
           _wcsicmp(path, exe.c_str()) == 0 && SUCCEEDED(link->GetArguments(args, MAX_PATH)) && wcscmp(args, arguments) == 0;
}

bool CheckLinks(const fs::path& programs, const fs::path& exe)
{
    const auto shortcut = programs / L"Atrium Plus.lnk";
    const auto legacy = programs / L"Atrium.lnk";
    const auto other = atrium::ModulePath();
    const auto old = programs / L"Previous";
    fs::create_directory(old);
    const auto previous = old / L"Atrium.exe";
    fs::copy_file(exe, previous);
    const auto registerApp = [&] { atrium::RegisterStartShortcut(programs.wstring(), exe.parent_path().wstring(), old.wstring()); };
    SaveLink(legacy, other, L"custom");
    registerApp();
    if (!Matches(legacy, other, L"custom") || !Matches(shortcut, exe, L"")) {
        std::cerr << "创建快捷方式或保留其他程序快捷方式失败。\n";
        return false;
    }
    SaveLink(shortcut, other, L"keep");
    registerApp();
    if (!Matches(shortcut, other, L"keep")) {
        std::cerr << "同名快捷方式被修改。\n";
        return false;
    }
    SaveLink(shortcut, previous, L"--debug-capturable");
    registerApp();
    if (!Matches(shortcut, exe, L"--debug-capturable")) {
        std::cerr << "安装目录变更后快捷方式迁移失败。\n";
        return false;
    }
    fs::remove(shortcut);
    SaveLink(legacy, exe, L"--debug-capturable");
    registerApp();
    if (fs::exists(legacy) || !Matches(shortcut, exe, L"--debug-capturable")) {
        std::cerr << "旧名称快捷方式迁移失败。\n";
        return false;
    }
    std::ofstream(shortcut, std::ios::binary | std::ios::trunc) << "incomplete";
    registerApp();
    std::string data;
    std::ifstream(shortcut, std::ios::binary) >> data;
    return data == "incomplete";
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2 || !fs::is_regular_file(argv[1]))
        return 1;
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    const auto root = fs::current_path() / (L"shortcut-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(root))
        return 1;
    const bool ok = CheckLinks(root, fs::absolute(argv[1]).make_preferred());
    fs::remove_all(root);
    atrium::ShutdownLog();
    if (!ok)
        std::cerr << "开始菜单快捷方式的目标、参数或原文件发生意外变化。\n";
    return ok ? 0 : 1;
}
