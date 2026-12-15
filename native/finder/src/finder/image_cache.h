#pragma once
#include <d2d1.h>
#include <wrl/client.h>
#include <list>
#include <string>
#include <unordered_map>
#include <unordered_set>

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
    std::unordered_set<std::wstring> waiting;

    void Trim() {
        // 保留本帧使用的图片，避免高分辨率屏幕上反复解码可见文件。
        auto pos = recent.end();
        while (bytes > budget && pos != recent.begin()) {
            auto it = images.find(*--pos);
            if (it->second.lastFrame == frame) continue;
            bytes -= it->second.bytes;
            images.erase(it);
            pos = recent.erase(pos);
        }
    }

public:
    void Clear() {
        images.clear();
        recent.clear();
        waiting.clear();
        bytes = 0;
    }
    void BeginFrame() { ++frame; waiting.clear(); }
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
        if (waiting.erase(key)) item.lastFrame = frame;
        item.bitmap.Attach(bitmap);
        auto size = bitmap->GetPixelSize();
        item.bytes = static_cast<size_t>(size.width) * size.height * 4;
        bytes += item.bytes;
        Trim();
    }
    ID2D1Bitmap* Get(const std::wstring& key) {
        auto it = images.find(key);
        if (it == images.end()) {
            waiting.insert(key);
            return nullptr;
        }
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
