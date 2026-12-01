#pragma once

#include <windows.h>
#include <map>
#include <functional>
#include <memory>
#include <string>

// UI-owned cache. Only the worker invokes shell providers; it never touches HWNDs.
class PreviewCache {
public:
    using Loader = std::function<HBITMAP(const std::wstring&, int)>;
    explicit PreviewCache(Loader loader = nullptr);
    ~PreviewCache();
    static bool supports(const std::wstring& path);
    void beginFrame();
    HBITMAP get(int index, const std::wstring& path, int size);
    bool collect();
    bool pending() const;
    void reset();

private:
    struct State;
    struct Cached { HBITMAP bitmap; unsigned long long used; };
    std::shared_ptr<State> state_;
    std::map<int, Cached> cache_;
    unsigned long long tick_ = 0;
};
