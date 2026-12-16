#include "xivrender/nr_recorder.hpp"
#include <wrl/client.h>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using xivrender::nr::GpuTrace;
using xivrender::nr::Recorder;
std::mutex mutex;
std::vector<std::string> lines;
void log(const std::string &text) {
    std::lock_guard lock(mutex);
    std::cout << text << '\n';
    lines.push_back(text);
}
void check(HRESULT result, const char *operation) {
    if (FAILED(result))
        throw std::runtime_error(std::string(operation) + " failed: " + std::to_string(result));
}
void require(bool condition, const char *reason) {
    if (!condition)
        throw std::runtime_error(reason);
}
bool logged(const std::string &a, const std::string &b = {}) {
    std::lock_guard lock(mutex);
    for (const auto &line : lines)
        if (line.find(a) != std::string::npos && line.find(b) != std::string::npos)
            return true;
    return false;
}
void expect(const std::string &a, const std::string &b = {}) {
    const auto deadline = GetTickCount64() + 8000;
    while (!logged(a, b)) {
        if (GetTickCount64() >= deadline)
            throw std::runtime_error("Missing recorder report: " + a + " / " + b);
        Sleep(10);
    }
}
struct List {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    explicit List(ID3D12Device *device) {
        check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
              "Create allocator");
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                        IID_PPV_ARGS(&commands)),
              "Create list");
    }
};
void run(ID3D12Device *device) {
    ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    check(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "Create queue");
    ComPtr<ID3D12Fence> gate, complete;
    check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)), "Create gate");
    check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&complete)), "Create completion fence");
    const auto execute = [&](List &list) {
        check(list.commands->Close(), "Close list");
        ID3D12CommandList *lists[]{list.commands.Get()};
        queue->ExecuteCommandLists(1, lists);
    };
    const auto submit = [&](List &list, std::uint64_t value) {
        execute(list);
        check(queue->Signal(complete.Get(), value), "Signal completion");
    };
    const auto wait = [&](std::uint64_t value) {
        const auto deadline = GetTickCount64() + 5000;
        while (complete->GetCompletedValue() < value) {
            require(GetTickCount64() < deadline, "Test GPU work timed out");
            Sleep(1);
        }
    };
    Recorder recorder;
    std::string error;
    require(!recorder.Begin(0, nullptr), "A stopped recorder returned a trace");
    require(recorder.Start(device, nullptr, {nullptr, complete.Get(), nullptr}, &log, error), error.c_str());
    require(!recorder.Start(device, nullptr, {nullptr, complete.Get(), nullptr}, &log, error),
            "A running recorder was restarted");

    // Every marker must reach the GPU in order, and a normal job stays silent
    // apart from the one-time confirmation.
    List normal(device);
    auto *trace = recorder.Begin(0, normal.commands.Get());
    require(trace && trace->version == GpuTrace::current_version, "No trace for a recording slot");
    trace->step("first");
    const std::uint32_t grid[]{4, 5, 6}, block[]{8, 8, 1};
    trace->step("test_kernel", true, grid, block);
    recorder.End(0);
    require(!trace->commands, "A finished trace kept its command list");
    submit(normal, 1);
    recorder.Submitted(0, 1);
    expect("active; 2 GPU steps", "markers reached 2");
    require(!logged("stall"), "A completed job was reported as stalled");

    // Hold the queue between two lists of one traced job: the report must name
    // the step that is executing, not the one before or after it.
    List before(device), after(device);
    trace = recorder.Begin(0, before.commands.Get());
    trace->step("first");
    trace->step("stuck_kernel", true, grid, block);
    execute(before);
    check(queue->Wait(gate.Get(), 1), "Hold queue");
    ComPtr<ID3D12GraphicsCommandList2> list2;
    check(after.commands.As(&list2), "Query marker list");
    trace->commands = list2.Get();
    trace->step("never_reached");
    recorder.End(0);
    submit(after, 2);
    recorder.Submitted(0, 2);
    // A second job behind it must be reported as not started.
    List behind(device);
    recorder.Begin(1, behind.commands.Get())->step("first");
    recorder.End(1);
    submit(behind, 3);
    recorder.Submitted(1, 3);
    expect("NR job 2: stuck in step #2 model kernel 'stuck_kernel' grid=4x5x6 block=8x8x1 of 3",
           "last finished #1 'first'");
    expect("NR job 3: the GPU never started it");
    require(!logged("'never_reached'"), "A step that had not begun was reported as running");
    check(gate->Signal(1), "Release queue");
    wait(3);
    expect("NR job 2 finished after about", "recovered");
    expect("NR job 3 finished after about", "recovered");

    // More steps than capacity must not write outside the trace.
    List overflow(device);
    trace = recorder.Begin(2, overflow.commands.Get());
    for (unsigned i = 0; i < GpuTrace::capacity + 5; ++i)
        trace->step("many");
    require(trace->count == GpuTrace::capacity && trace->untracked == 5, "Trace capacity was not bounded");
    recorder.End(2);
    submit(overflow, 4);
    recorder.Submitted(2, 4);
    wait(4);

    // Markers must stay readable after the device itself is gone.
    List doomed(device), rest(device);
    trace = recorder.Begin(0, doomed.commands.Get());
    trace->step("before_loss");
    trace->step("lost_kernel", true, grid, block);
    execute(doomed);
    check(queue->Signal(gate.Get(), 2), "Signal started work");
    check(queue->Wait(gate.Get(), 3), "Hold doomed queue");
    check(rest.commands.As(&list2), "Query marker list");
    trace->commands = list2.Get();
    trace->step("never_reached");
    recorder.End(0);
    submit(rest, 5);
    recorder.Submitted(0, 5);
    const auto deadline = GetTickCount64() + 5000;
    while (gate->GetCompletedValue() < 2) {
        require(GetTickCount64() < deadline, "Doomed work did not start");
        Sleep(1);
    }
    ComPtr<ID3D12Device5> device5;
    check(device->QueryInterface(IID_PPV_ARGS(&device5)), "Query ID3D12Device5");
    device5->RemoveDevice();
    expect("GPU lost after", "NR job 5: stuck in step #2 model kernel 'lost_kernel'");
    expect("device status: NR 0x887a");
    recorder.Stop();
    recorder.Stop();
}
} // namespace

int main() {
    try {
        ComPtr<ID3D12Device> device;
        const auto created = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
        if (FAILED(created)) {
            std::cout << "SKIP: no D3D12 device\n";
            return 0;
        }
        run(device.Get());
        std::cout << "PASS: NR crash recorder markers, stall, recovery, capacity and device loss\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
