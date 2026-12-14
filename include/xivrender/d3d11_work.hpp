#pragma once
#include <d3d11.h>
#include <wrl/client.h>
#include <mutex>
namespace xivrender::d3d11_work {
// NR and FG both use the game's immediate context. Serialize complete private
// state transactions, rather than allowing individual D3D11 calls from the
// native SR thread and Present thread to interleave.
inline std::recursive_mutex &mutex() {
    static auto *value = new std::recursive_mutex;
    return *value;
}
struct MultithreadStatus {
    bool supported = false;
    bool previously_protected = false;
    bool now_protected = false;
};
namespace detail {
inline Microsoft::WRL::ComPtr<ID3D10Multithread> &multithread() {
    static auto *value = new Microsoft::WRL::ComPtr<ID3D10Multithread>;
    return *value;
}
inline ID3D11Device *&attached_device() {
    static ID3D11Device *device = nullptr;
    return device;
}
} // namespace detail
inline MultithreadStatus attach_device(ID3D11Device *device, bool *changed = nullptr) {
    if (changed) *changed = false;
    std::lock_guard lock(mutex());
    if (detail::attached_device() == device && (device == nullptr || detail::multithread())) {
        MultithreadStatus s{};
        if (detail::multithread()) {
            s.supported = true;
            s.previously_protected = detail::multithread()->GetMultithreadProtected() != FALSE;
            s.now_protected = s.previously_protected;
        }
        return s;
    }
    detail::multithread().Reset();
    detail::attached_device() = device;
    if (changed) *changed = true;
    MultithreadStatus s{};
    if (!device) return s;
    Microsoft::WRL::ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
        s.supported = true;
        s.previously_protected = mt->GetMultithreadProtected() != FALSE;
        if (!s.previously_protected)
            mt->SetMultithreadProtected(TRUE);
        s.now_protected = mt->GetMultithreadProtected() != FALSE;
        detail::multithread() = std::move(mt);
    }
    return s;
}
inline void detach_device() {
    std::lock_guard lock(mutex());
    detail::multithread().Reset();
    detail::attached_device() = nullptr;
}
// A recursive mutex alone cannot distinguish an engine draw from a callback
// made inside native SR/NR/presentation. Optional preview work must not swap
// context state or destroy runtimes in the middle of those operations.
inline thread_local unsigned private_depth = 0;
inline bool in_private_work() { return private_depth != 0; }
struct Guard {
    std::unique_lock<std::recursive_mutex> lock{mutex()};
    Microsoft::WRL::ComPtr<ID3D10Multithread> mt;
    bool mt_entered = false;
    Guard() {
        ++private_depth;
        mt = detail::multithread();
        if (mt) {
            mt->Enter();
            mt_entered = true;
        }
    }
    void unlock() {
        if (mt_entered) {
            mt_entered = false;
            mt->Leave();
            mt.Reset();
        }
        if (lock.owns_lock())
            lock.unlock();
    }
    ~Guard() {
        if (mt_entered) {
            mt_entered = false;
            mt->Leave();
            mt.Reset();
        }
        --private_depth;
    }
};
} // namespace xivrender::d3d11_work
