#include "xivrender/nr_recorder.hpp"
#include <windows.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <sstream>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace xivrender::nr {
namespace {
using Microsoft::WRL::ComPtr;
constexpr std::uint64_t removed = std::numeric_limits<std::uint64_t>::max();
constexpr std::size_t memory_bytes = 65536; // Existing-heap size and alignment granularity.
constexpr std::size_t slot_bytes = 64;
// Windows resets a hung GPU after about two seconds. Report well before that,
// then again just before it, in case the process dies with the device.
constexpr ULONGLONG first_report_ms = 700, second_report_ms = 1700;
constexpr unsigned report_limit = 60;

std::string code(HRESULT value) {
    std::ostringstream out;
    out << "0x" << std::hex << static_cast<unsigned>(value);
    switch (value) {
    case S_OK: out << " (still valid)"; break;
    case DXGI_ERROR_DEVICE_HUNG: out << " (hung: this device's own work was blamed)"; break;
    case DXGI_ERROR_DEVICE_RESET: out << " (reset: another device's work was blamed)"; break;
    case DXGI_ERROR_DEVICE_REMOVED: out << " (removed)"; break;
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: out << " (driver internal error)"; break;
    }
    return out.str();
}
std::string fence_text(ID3D12Fence *fence) {
    if (!fence)
        return "n/a";
    const auto value = fence->GetCompletedValue();
    return value == removed ? "REMOVED" : std::to_string(value);
}
void describe(std::ostringstream &out, const GpuTrace &trace, std::uint32_t number) {
    const auto &step = trace.steps[number - 1];
    out << '#' << number << ' ' << (step.kernel ? "model kernel " : "") << '\'' << step.name << '\'';
    if (step.kernel)
        out << " grid=" << step.grid[0] << 'x' << step.grid[1] << 'x' << step.grid[2]
            << " block=" << step.block[0] << 'x' << step.block[1] << 'x' << step.block[2];
    if (step.batch > 1)
        out << " batch=" << step.batch;
}
std::string page_fault(ID3D12Device *device) {
    ComPtr<ID3D12DeviceRemovedExtendedData> data;
    D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
    if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&data))) ||
        FAILED(data->GetPageFaultAllocationOutput(&fault)))
        return "page fault data unavailable";
    if (!fault.PageFaultVA)
        return "no GPU page fault reported (consistent with a timeout)";
    std::ostringstream out;
    out << "GPU page fault at 0x" << std::hex << fault.PageFaultVA << std::dec;
    const auto list = [&](const char *label, const D3D12_DRED_ALLOCATION_NODE *node) {
        for (unsigned i = 0; node && i < 6; node = node->pNext, ++i) {
            out << "; " << label << " type=" << int(node->AllocationType) << " name=";
            if (node->ObjectNameA)
                out << node->ObjectNameA;
            else if (node->ObjectNameW)
                for (auto *c = node->ObjectNameW; *c; ++c)
                    out << (*c < 128 ? char(*c) : '?');
            else
                out << "unnamed";
        }
    };
    list("existing", fault.pHeadExistingAllocationNode);
    list("recently freed", fault.pHeadRecentFreedAllocationNode);
    return out.str();
}
} // namespace

struct Recorder::State {
    struct Job {
        enum class Phase { Idle, Recording, Submitted } phase = Phase::Idle;
        GpuTrace trace;
        ComPtr<ID3D12GraphicsCommandList2> commands;
        std::uint64_t value = 0;
        ULONGLONG since = 0;
        unsigned reports = 0;
    };
    std::mutex mutex;
    std::condition_variable wake;
    bool stopped = false, announced = false;
    unsigned reports = 0;
    Log log = nullptr;
    ComPtr<ID3D12Device> device12;
    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D12Fence> input, complete, retire;
    void *memory = nullptr;
    ComPtr<ID3D12Heap> heap;
    ComPtr<ID3D12Resource> markers;
    std::array<Job, max_slots> jobs;
    std::atomic<const char *> cpu_phase{nullptr};
    std::atomic<ULONGLONG> cpu_phase_since{0};
    std::atomic<std::uint64_t> cpu_phase_seq{0};
    std::uint64_t cpu_reported_seq = 0;
    unsigned cpu_reported_tier = 0;

    ~State() { release(); }
    void release() {
        for (auto &job : jobs) {
            job.commands.Reset();
            job.phase = Job::Phase::Idle;
        }
        markers.Reset();
        heap.Reset();
        if (memory)
            VirtualFree(memory, 0, MEM_RELEASE);
        memory = nullptr;
        input.Reset();
        complete.Reset();
        retire.Reset();
        device11.Reset();
        device12.Reset();
    }
    volatile std::uint32_t *marker(unsigned slot) const {
        return reinterpret_cast<volatile std::uint32_t *>(static_cast<char *>(memory) + slot * slot_bytes);
    }
    std::string progress(unsigned slot) const {
        const auto &job = jobs[slot];
        const auto &trace = job.trace;
        const auto finished = std::min(std::uint32_t(marker(slot)[0]), trace.count);
        const auto started = std::min(std::uint32_t(marker(slot)[1]), trace.count);
        std::ostringstream out;
        out << "NR job " << job.value << ": ";
        if (!started)
            out << "the GPU never started it (" << trace.count
                << " steps recorded); it is waiting for game input or is behind other GPU work";
        else if (finished >= trace.count)
            out << "all " << trace.count << " steps finished; its completion was not seen before this report";
        else {
            out << "stuck in step ";
            describe(out, trace, finished + 1);
            out << " of " << trace.count;
            if (finished) {
                out << "; last finished ";
                describe(out, trace, finished);
            }
            // Steps the GPU has begun beyond the first unfinished one.
            if (started > finished + 1) {
                out << "; also begun";
                const auto last = std::min(started, finished + 5);
                for (auto i = finished + 2; i <= last; ++i) {
                    out << (i == finished + 2 ? " " : ", ");
                    describe(out, trace, i);
                }
                if (started > last)
                    out << " and " << started - last << " more";
            }
        }
        if (trace.untracked)
            out << "; " << trace.untracked << " later steps untracked";
        return out.str();
    }
    std::string fences() const {
        return "fences input=" + fence_text(input.Get()) + " complete=" + fence_text(complete.Get()) +
               " retire=" + fence_text(retire.Get());
    }
};

Recorder::~Recorder() {
    // Outstanding GPU work may still write the markers. The owning pipeline
    // calls Stop after retirement; otherwise keep the memory until exit.
    if (state_)
        (void)new std::shared_ptr<State>(std::move(state_));
}

bool Recorder::Start(ID3D12Device *device, ID3D11Device *game, const Fences &fences, Log log,
                     std::string &error) {
    error.clear();
    if (state_ || !device || !fences.complete || !log) {
        error = "recorder is already running or missing its device, fence or log";
        return false;
    }
    const auto failed = [&](const char *operation, HRESULT result) {
        error = std::string(operation) + " failed: " + code(result);
        return false;
    };
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
    auto result = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options));
    if (FAILED(result) ||
        !(options.WriteBufferImmediateSupportFlags & D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT))
        return failed("GPU marker support query", FAILED(result) ? result : E_NOTIMPL);
    ComPtr<ID3D12Device3> device3;
    if (FAILED(result = device->QueryInterface(IID_PPV_ARGS(&device3))))
        return failed("ID3D12Device3 query", result);
    auto next = std::make_shared<State>();
    next->memory = VirtualAlloc(nullptr, memory_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!next->memory)
        return failed("Marker memory", HRESULT_FROM_WIN32(GetLastError()));
    if (FAILED(result = device3->OpenExistingHeapFromAddress(next->memory, IID_PPV_ARGS(&next->heap))))
        return failed("Marker heap", result);
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = max_slots * slot_bytes;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    if (FAILED(result = device->CreatePlacedResource(next->heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                     nullptr, IID_PPV_ARGS(&next->markers))))
        return failed("Marker buffer", result);
    next->markers->SetName(L"XIVRender NR progress markers");
    const auto address = next->markers->GetGPUVirtualAddress();
    for (unsigned i = 0; i < max_slots; ++i) {
        next->jobs[i].trace.finished_address = address + i * slot_bytes;
        next->jobs[i].trace.started_address = address + i * slot_bytes + sizeof(std::uint32_t);
    }
    next->device12 = device;
    next->device11 = game;
    next->input = fences.input;
    next->complete = fences.complete;
    next->retire = fences.retire;
    next->log = log;
    // A hung game can be torn down while the watcher still runs. Its code must
    // stay mapped, so it is detached and this module is kept for the process.
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(&Recorder::Watch), &pinned))
        return failed("Keep watcher module", HRESULT_FROM_WIN32(GetLastError()));
    try {
        std::thread(&Recorder::Watch, next).detach();
    } catch (const std::system_error &) {
        error = "Could not start the watcher thread";
        return false;
    }
    state_ = std::move(next);
    return true;
}

GpuTrace *Recorder::Begin(unsigned slot, ID3D12GraphicsCommandList *commands) {
    if (!state_ || slot >= max_slots || !commands)
        return nullptr;
    auto &s = *state_;
    std::lock_guard lock(s.mutex);
    auto &job = s.jobs[slot];
    job.commands.Reset();
    job.phase = State::Job::Phase::Idle;
    if (FAILED(commands->QueryInterface(IID_PPV_ARGS(&job.commands))))
        return nullptr;
    s.marker(slot)[0] = s.marker(slot)[1] = 0;
    job.trace.count = job.trace.untracked = 0;
    job.trace.identity = commands;
    job.trace.commands = job.commands.Get();
    job.value = 0;
    job.reports = 0;
    job.phase = State::Job::Phase::Recording;
    return &job.trace;
}

void Recorder::End(unsigned slot) {
    if (!state_ || slot >= max_slots)
        return;
    // The watcher reads a trace only once it is Submitted, under the mutex.
    if (auto &job = state_->jobs[slot]; job.phase == State::Job::Phase::Recording)
        job.trace.finish();
}

void Recorder::Submitted(unsigned slot, std::uint64_t value) {
    if (!state_ || slot >= max_slots)
        return;
    std::lock_guard lock(state_->mutex);
    auto &job = state_->jobs[slot];
    if (job.phase != State::Job::Phase::Recording)
        return;
    job.commands.Reset();
    job.value = value;
    job.since = GetTickCount64();
    job.phase = State::Job::Phase::Submitted;
}

void Recorder::EnterPhase(const char *name) {
    if (!state_)
        return;
    state_->cpu_phase_since.store(GetTickCount64(), std::memory_order_relaxed);
    state_->cpu_phase_seq.fetch_add(1, std::memory_order_relaxed);
    state_->cpu_phase.store(name, std::memory_order_release);
}

void Recorder::LeavePhase() {
    if (!state_)
        return;
    const char *name = state_->cpu_phase.exchange(nullptr, std::memory_order_acq_rel);
    if (!name)
        return;
    const auto since = state_->cpu_phase_since.load(std::memory_order_relaxed);
    const auto elapsed = GetTickCount64() - since;
    if (elapsed >= first_report_ms && state_->log)
        state_->log("NR crash recorder: CPU phase '" + std::string(name) + "' finished after " +
                    std::to_string(elapsed) + " ms");
}

void Recorder::Stop() {
    if (!state_)
        return;
    {
        std::lock_guard lock(state_->mutex);
        state_->stopped = true;
        state_->release();
    }
    state_->wake.notify_all();
    state_.reset();
}

void Recorder::Watch(std::shared_ptr<State> state) {
    auto &s = *state;
    std::unique_lock lock(s.mutex);
    while (!s.stopped) {
        s.wake.wait_for(lock, std::chrono::milliseconds(50));
        if (s.stopped)
            return;
        std::vector<std::string> lines;
        const auto done = s.complete->GetCompletedValue();
        const auto now = GetTickCount64();
        const bool lost = done == removed;
        if (const char *phase = s.cpu_phase.load(std::memory_order_acquire)) {
            const auto seq = s.cpu_phase_seq.load(std::memory_order_relaxed);
            const auto since = s.cpu_phase_since.load(std::memory_order_relaxed);
            if (seq != s.cpu_reported_seq) {
                s.cpu_reported_seq = seq;
                s.cpu_reported_tier = 0;
            }
            const auto age = now >= since ? now - since : 0;
            const unsigned tier = age >= 30000 ? 4 : age >= 10000 ? 3 : age >= 3000 ? 2 : age >= first_report_ms ? 1 : 0;
            if ((lost || tier > s.cpu_reported_tier) && s.reports < report_limit) {
                s.cpu_reported_tier = tier;
                ++s.reports;
                lines.push_back(std::string(lost ? "GPU lost while in CPU phase '" : "CPU phase '") + phase +
                                "' blocked for " + std::to_string(age) + " ms; " + s.fences());
            }
        }
        unsigned active_jobs = 0;
        for (unsigned i = 0; i < max_slots; ++i)
            if (s.jobs[i].phase == State::Job::Phase::Submitted && (lost || done < s.jobs[i].value))
                ++active_jobs;
        for (unsigned i = 0; i < max_slots; ++i) {
            auto &job = s.jobs[i];
            if (job.phase != State::Job::Phase::Submitted)
                continue;
            const auto age = now - job.since;
            if (!lost && done >= job.value) {
                if (job.reports)
                    lines.push_back("NR job " + std::to_string(job.value) + " finished after about " +
                                    std::to_string(age) + " ms; the GPU recovered");
                const auto kernels = std::count_if(job.trace.steps.begin(), job.trace.steps.begin() + job.trace.count,
                                                   [](const auto &step) { return step.kernel; });
                // The first evaluation proves that markers really work here.
                // Creation is a single step and launches no tracked kernels.
                if (!s.announced && job.trace.count > 1) {
                    s.announced = true;
                    const auto end = job.trace.steps.begin() + job.trace.count;
                    const auto first =
                        std::find_if(job.trace.steps.begin(), end, [](const auto &step) { return step.kernel; });
                    lines.push_back("active; " + std::to_string(job.trace.count) + " GPU steps per NR job, " +
                                    (first != end ? "including " + std::to_string(kernels) +
                                                        " model kernels starting with '" + first->name + "'"
                                                  : std::string("model kernels not tracked (the NR helper "
                                                                "XIVRender_nvngx.dll_nr.dll is outdated or "
                                                                "could not hook the driver)")) +
                                    "; markers reached " + std::to_string(s.marker(i)[0]));
                }
                job.phase = State::Job::Phase::Idle;
                continue;
            }
            const unsigned due = age >= second_report_ms ? 2 : age >= first_report_ms ? 1 : 0;
            if (lost || (job.reports < due && s.reports < report_limit)) {
                job.reports = due;
                ++s.reports;
                lines.push_back((lost ? "GPU lost after " : "stall of ") + std::to_string(age) + " ms; " +
                                s.progress(i) + "; active_jobs=" + std::to_string(active_jobs) + "; " +
                                s.fences());
            }
        }
        const auto log = s.log;
        const auto device12 = s.device12;
        const auto device11 = s.device11;
        // Never hold the mutex across file or device calls: the render thread
        // takes it for every NR frame.
        lock.unlock();
        if (lost) {
            lines.push_back("device status: NR " + code(device12->GetDeviceRemovedReason()) + ", game " +
                            (device11 ? code(device11->GetDeviceRemovedReason()) : std::string("n/a")) + "; " +
                            page_fault(device12.Get()));
        }
        for (const auto &line : lines)
            log("NR crash recorder: " + line);
        if (lost)
            return;
        lock.lock();
    }
}
} // namespace xivrender::nr
