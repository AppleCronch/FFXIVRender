#pragma once
#include "nr_trace.hpp"
#include <d3d11.h>
#include <cstdint>
#include <memory>
#include <string>

namespace xivrender::nr {
// Records how far the GPU got inside each NR command list and reports it when a
// job stalls or the device is lost. Markers live in ordinary process memory, so
// they stay readable after device removal. A watcher thread does the reporting
// because the render thread is usually blocked by the same hang. Diagnostic
// only: it never waits on the GPU and NR runs normally when it is unavailable.
class Recorder {
  public:
    using Log = void (*)(const std::string &);
    static constexpr unsigned max_slots = 3;
    struct Fences {
        ID3D12Fence *input = nullptr, *complete = nullptr, *retire = nullptr;
    };
    Recorder() = default;
    ~Recorder();
    Recorder(const Recorder &) = delete;
    Recorder &operator=(const Recorder &) = delete;

    bool Start(ID3D12Device *, ID3D11Device *game, const Fences &, Log, std::string &error);
    // The slot's previous GPU work must have retired. Returns null when off.
    GpuTrace *Begin(unsigned slot, ID3D12GraphicsCommandList *);
    // Call before the list is closed, then after it was submitted. A recording
    // that is abandoned instead needs no call; the next Begin discards it.
    void End(unsigned slot);
    void Submitted(unsigned slot, std::uint64_t completion_value);
    // Track synchronous CPU-side pipeline phases (Prepare, RecordEvaluate,
    // Submit, Composite, etc.) so the watcher thread reports if the render
    // thread blocks inside the driver before or after GPU submission.
    void EnterPhase(const char *name);
    void LeavePhase();
    // Only after every submitted list has retired. Releases the marker memory.
    void Stop();

  private:
    struct State;
    static void Watch(std::shared_ptr<State>);
    std::shared_ptr<State> state_;
};
} // namespace xivrender::nr
