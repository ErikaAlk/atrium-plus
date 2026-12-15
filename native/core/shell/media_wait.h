// 媒体监听线程的 WinRT 初始化、异步等待和事件唤醒。
#pragma once

#include <windows.h>
#include <roapi.h>
#include <asyncinfo.h>
#include <windows.foundation.h>
#include <winrt/base.h>

#include <atomic>
#include <memory>
#include <utility>

namespace atrium::media_wait {

namespace Wf = ABI::Windows::Foundation;

struct ScopedHandle {
    HANDLE handle = nullptr;
    explicit ScopedHandle(HANDLE h) : handle(h) {}
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ~ScopedHandle()
    {
        if (handle)
            CloseHandle(handle);
    }
};

struct RoInitScope {
    bool ok = SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED));
    RoInitScope() = default;
    RoInitScope(const RoInitScope&) = delete;
    RoInitScope& operator=(const RoInitScope&) = delete;
    ~RoInitScope()
    {
        if (ok)
            RoUninitialize();
    }
};

// 每次等待独占一个事件。超时后到达的回调仍持有该事件，不会唤醒后续请求。
template<typename HandlerT, typename OpT> struct AsyncWaitHandler : winrt::implements<AsyncWaitHandler<HandlerT, OpT>, HandlerT, IAgileObject> {
    winrt::handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    HRESULT STDMETHODCALLTYPE Invoke(OpT* /*asyncInfo*/, Wf::AsyncStatus /*status*/) noexcept override
    {
        SetEvent(done.get());
        return S_OK;
    }
};

template<typename HandlerT, typename SenderT, typename ArgsT> struct WakeEventHandler
    : winrt::implements<WakeEventHandler<HandlerT, SenderT, ArgsT>, HandlerT, IAgileObject> {
    // 已经开始执行的回调可能在会话移除后才结束。
    std::shared_ptr<ScopedHandle> wake;
    std::shared_ptr<std::atomic_bool> flag;
    explicit WakeEventHandler(std::shared_ptr<ScopedHandle> w, std::shared_ptr<std::atomic_bool> f = {}) : wake(std::move(w)), flag(std::move(f)) {}
    HRESULT STDMETHODCALLTYPE Invoke(SenderT* /*sender*/, ArgsT* /*args*/) noexcept override
    {
        if (flag)
            flag->store(true, std::memory_order_release);
        SetEvent(wake->handle);
        return S_OK;
    }
};

template<typename HandlerT, typename OpT> bool AwaitAsync(OpT* op, HANDLE stopEvent, DWORD timeoutMs)
{
    if (!op)
        return false;
    auto handler = winrt::make_self<AsyncWaitHandler<HandlerT, OpT>>();
    if (!handler->done || FAILED(op->put_Completed(handler.get())))
        return false;
    HANDLE handles[2] = {stopEvent, handler->done.get()};
    if (WaitForMultipleObjects(2, handles, FALSE, timeoutMs) == WAIT_OBJECT_0 + 1)
        return true;
    // 停止监听或等待超时后，取消仍在处理的请求。
    winrt::com_ptr<Wf::IAsyncInfo> info;
    if (SUCCEEDED(op->QueryInterface(IID_PPV_ARGS(info.put()))))
        info->Cancel();
    return false;
}

} // namespace atrium::media_wait
