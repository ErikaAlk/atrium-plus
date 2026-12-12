#pragma once
#include <d2d1.h>
#include <wrl/client.h>
#include <list>
#include <string>
#include <unordered_map>

class ImageCache {
    struct Item {
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
        std::list<std::wstring>::iterator position;
        size_t bytes;
        unsigned long long lastFrame;
        double born;
    };
    static constexpr size_t budget = 96 * 1024 * 1024;
    size_t bytes = 0;
    unsigned long long frame = 1;
    std::list<std::wstring> recent;
    std::unordered_map<std::wstring, Item> images;

    void Trim() {
        // 保留本帧使用的图片，避免高分辨率屏幕上反复解码可见文件。
        while (bytes > budget && !recent.empty()) {
            auto it = images.find(recent.back());
            if (it->second.lastFrame == frame) break;
            bytes -= it->second.bytes;
            images.erase(it);
            recent.pop_back();
        }
    }

public:
    void Clear() {
        images.clear();
        recent.clear();
        bytes = 0;
    }
    void BeginFrame() { ++frame; }
    void EndFrame() { Trim(); }
    void Put(const std::wstring& key, ID2D1Bitmap* bitmap, double now) {
        auto [it, created] = images.try_emplace(key);
        auto& item = it->second;
        if (created) {
            recent.push_front(key);
            item.position = recent.begin();
            item.born = now;
            item.lastFrame = 0;
        } else bytes -= item.bytes;
        item.bitmap.Attach(bitmap);
        auto size = bitmap->GetPixelSize();
        item.bytes = static_cast<size_t>(size.width) * size.height * 4;
        bytes += item.bytes;
        Trim();
    }
    ID2D1Bitmap* Get(const std::wstring& key) {
        auto it = images.find(key);
        if (it == images.end()) return nullptr;
        auto& item = it->second;
        recent.splice(recent.begin(), recent, item.position);
        item.lastFrame = frame;
        return item.bitmap.Get();
    }
    double& Born(const std::wstring& key) { return images.at(key).born; }
    template<class Predicate>
    void RemoveIf(Predicate expired) {
        for (auto it = images.begin(); it != images.end();) {
            if (!expired(it->first)) { ++it; continue; }
            recent.erase(it->second.position);
            bytes -= it->second.bytes;
            it = images.erase(it);
        }
    }
};
