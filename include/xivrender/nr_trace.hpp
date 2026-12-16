#pragma once
#include <d3d12.h>
#include <array>
#include <cstdint>
#include <cstdio>

namespace xivrender::nr {
// GPU progress markers for one NR command list. This plain layout is shared by
// the addon and the private NR caller DLL, which adds one step per model kernel.
// Both are always built and shipped together; version rejects a stale DLL pair.
// Step N covers every command from its own marker up to the next one.
struct GpuTrace {
    static constexpr std::uint32_t current_version = 1, capacity = 1024;
    struct Step {
        char name[96];
        std::uint32_t grid[3], block[3];
        std::uint32_t batch;
        bool kernel;
    };
    std::uint32_t version = current_version;
    std::uint32_t count = 0, untracked = 0;
    ID3D12GraphicsCommandList *identity = nullptr;  // Borrowed while recording only.
    ID3D12GraphicsCommandList2 *commands = nullptr; // Same list, marker interface.
    std::uint64_t finished_address = 0, started_address = 0;
    std::array<Step, capacity> steps;

    // Order matters: "finished" waits for all earlier GPU work to complete,
    // "started" only for it to have begun. Neither adds a barrier or a stall.
    void step(const char *name, bool kernel = false, const std::uint32_t *grid = nullptr,
              const std::uint32_t *block = nullptr, std::uint32_t batch = 1) {
        if (!commands)
            return;
        if (count >= capacity) {
            ++untracked; // The last tracked step then covers the remainder.
            return;
        }
        auto &entry = steps[count];
        std::snprintf(entry.name, sizeof(entry.name), "%s", name ? name : "unnamed");
        for (unsigned i = 0; i < 3; ++i) {
            entry.grid[i] = grid ? grid[i] : 0;
            entry.block[i] = block ? block[i] : 0;
        }
        entry.batch = batch;
        entry.kernel = kernel;
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER writes[]{{finished_address, count},
                                                            {started_address, count + 1}};
        constexpr D3D12_WRITEBUFFERIMMEDIATE_MODE modes[]{D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT,
                                                          D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN};
        commands->WriteBufferImmediate(2, writes, modes);
        ++count;
    }
    void finish() {
        if (!commands)
            return;
        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER write{finished_address, count};
        constexpr auto mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
        commands->WriteBufferImmediate(1, &write, &mode);
        identity = nullptr;
        commands = nullptr;
    }
};
} // namespace xivrender::nr
