// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: the game's shader programs and the pipelines built from them. A program is a
// guest shader (by the hash of its code) with its translated permutations; a pipeline is keyed by
// the permutations of its stages and the fixed-function state. The GPU thread selects (and, when
// missing, creates) them per draw; draw-preparation workers select ahead of it, read-only. New
// graphics pipelines of passes drawn every frame are compiled on worker threads
// (BB_ASYNC_PIPELINES). Everything created is written to the pipeline cache on disk and preloaded
// at the next start (pipeline_store.cpp).
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>
#include <tsl/robin_map.h>

#include "render/pipeline.h"
#include "shader/profile.h"
#include "shader/recompiler.h"
#include "shader/specialization.h"
#include "vulkan/descriptor_heap.h"

namespace BbCp {
class CommandProcessor;
}

namespace Gcn {
union Regs;
}

namespace Serialization {
struct Archive;
}

namespace Vulkan {

class Instance;
class Scheduler;

struct SpirvIoInfo {
    u64 in_loc_mask = 0;
    u64 out_loc_mask = 0;
    bool valid = false;
    bool has_cldist = false;
    bool uses_motion_set1 = false;
};

/// A guest shader program and its translated permutations (one per specialization).
struct Program {
    using SpirvIoInfo = Vulkan::SpirvIoInfo;
    struct Module {
        vk::ShaderModule module;
        Shader::StageSpecialization spec;
        SpirvIoInfo spv_io{};
        u64 spec_digest = 0;
        u16 pure_cube_sampler_mask = 0u;
    };
    static constexpr size_t MaxPermutations = 8;
    using ModuleList = boost::container::small_vector<Module, MaxPermutations>;

    Shader::Info info;
    ModuleList modules{};
    size_t last_used = 0; ///< permutation of the previous lookup, compared first
    /// Monotonic floor for allocating new permutation indices so runtime compiles and
    /// incremental pre-bakes can never overwrite an existing on-disk `perm_idx` slot that
    /// was skipped during `WarmUp()`.
    size_t min_next_perm_idx = 0;
    /// `info` as translated, for draw-preparation workers (they must not read `info`, whose user
    /// data the GPU thread rewrites every draw). Guarded by PipelineCache::programs_mutex.
    std::unique_ptr<Shader::Info> info_template;

    Program() = default;
    Program(Shader::HwStage stage, Shader::SwStage l_stage, Shader::ShaderParams params)
        : info{stage, l_stage, params} {}

    [[nodiscard]] size_t NextFreePermIdx() const noexcept {
        return std::max(modules.size(), min_next_perm_idx);
    }

    void ReserveDiskPermIdx(size_t perm_idx) noexcept {
        min_next_perm_idx = std::max(min_next_perm_idx, perm_idx + 1);
    }

    void AddPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec,
                   SpirvIoInfo spv_io = {}, u64 spec_digest = 0,
                   u16 pure_cube_sampler_mask = 0u) {
        modules.push_back(
            Module{module, std::move(spec), spv_io, spec_digest, pure_cube_sampler_mask});
        min_next_perm_idx = std::max(min_next_perm_idx, modules.size());
    }

    /// At its index as cached: permutation hashes include the index.
    void InsertPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec,
                      size_t perm_idx, SpirvIoInfo spv_io = {}, u64 spec_digest = 0,
                      u16 pure_cube_sampler_mask = 0u) {
        modules.resize(std::max(modules.size(), perm_idx + 1));
        modules[perm_idx] =
            Module{module, std::move(spec), spv_io, spec_digest, pure_cube_sampler_mask};
        min_next_perm_idx = std::max(min_next_perm_idx, perm_idx + 1);
    }
};

/// Indirect draws: the user data registers the vertex and instance offsets go to.
struct DrawIndirectParams {
    u16 vertex_sgpr_offset;
    u32 instance_sgpr_offset;
};

/// The state of one pipeline selection. The GPU thread owns one (PipelineCache::sel);
/// draw-preparation workers use their own with their register copies.
struct PipelineSelection {
    const Gcn::Regs* regs{};
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    std::array<const Shader::Info*, MaxShaderStages> infos{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
    std::array<u64, MaxShaderStages> stage_spec_digests{};
    std::array<u16, MaxShaderStages> stage_pure_cube_masks{};
    std::optional<Shader::Gcn::FetchShaderData> fetch_shader{};
    GraphicsPipelineKey graphics_key{};
    bool motion = false;
    bool async_probe = false;
    bool async_spv_miss = false;
    DrawIndirectParams draw_indirect_params{};
    struct PrepWorker* worker{}; ///< set: read-only selection for a draw-preparation worker
    struct AsyncCompileCtx* async_ctx{}; ///< set: background SPV+PSO compilation worker context
};

/// A draw-preparation worker's own program state (see vk_draw_prep.h).
struct PrepWorker {
    struct Stage {
        const Program* program;
        const Shader::Info* worker_info;
        u64 hash;
        Shader::HwStage hw_stage;
        VAddr pgm_base;
        const std::vector<u32>* flat;
        Shader::SwStage sw_stage{};
        u32 perm_idx = 0;
    };
    struct ProgramState {
        Shader::Info info;
        size_t last_perm_idx = 0;
        explicit ProgramState(const Shader::Info& tmpl) : info{tmpl} {}
    };
    // Node-based: stages and info_mru keep stable pointers to these states while later programs
    // are inserted.
    std::unordered_map<const Program*, ProgramState> infos;
    std::array<std::pair<const Program*, ProgramState*>, 64> info_mru{};
    boost::container::static_vector<Stage, MaxShaderStages> stages;
    bool failed = false;
};

struct PreparedDraw;
class PipelineCompiler;

/// Phase 4.1: Heap-allocated per-worker graphics PSO selection & specialization state
/// (`+0 B` static `PT_TLS`). Owns private `Shader::Info` clones, fetch-shader decode cache,
/// flat-UD specialization memos, and vertex-table `vsharps` so `GXWorker:1..5` never touch
/// shared `Program::info` or `FastSelect` mutable fields.
struct MtWorkerPsoState {
    struct CachedFetch {
        std::vector<u32> words;
        Shader::Gcn::FetchShaderData data;
    };
    struct StageMemo {
        u64 last_flat_hash = 0;
        u32 last_flat_words = 0;
        std::array<u32, 4> last_ud_head{};
        Shader::Backend::Bindings last_start{};
    };

    PrepWorker prep_worker{};
    PipelineSelection sel{};
    std::unordered_map<const void*, Shader::Info> stage_info_cache;
    std::array<std::pair<const void*, Shader::Info*>, 64> stage_info_mru{};
    std::unordered_map<const void*, StageMemo> stage_memo_cache;
    std::array<std::pair<const void*, StageMemo*>, 64> stage_memo_mru{};
    std::unordered_map<const u32*, CachedFetch> fetch_map;
    std::array<std::pair<const u32*, const CachedFetch*>, 64> fetch_mru{};
    std::array<const Shader::Info*, MaxShaderStages> bound_stage_infos{};
    boost::container::static_vector<Gcn::Buffer, Shader::NUM_BUFFERS> vsharps;
    bool has_vsharps = false;

    void ResetForPass() noexcept {
        bound_stage_infos.fill(nullptr);
        vsharps.clear();
        has_vsharps = false;
    }
};

class PipelineCache {
public:
    explicit PipelineCache(const Instance& instance, Scheduler& scheduler,
                           BbCp::CommandProcessor* liverpool, u32 sparse_page_shift,
                           bool defer_prewarm = false);
    ~PipelineCache();

    /// Starts startup shader/PSO prewarm (called automatically from ctor unless `defer_prewarm` is
    /// true, in which case `Rasterizer` invokes it once all native passes are constructed).
    void StartPrewarm(std::function<void()> post_warmup_cb = {});
    /// Cancels and joins the background prewarm thread before owning passes are destroyed.
    void CancelAndJoinPrewarm();
    void EnsurePrewarmDone();

    /// Returns the shared persistent driver `VkPipelineCache` handle (or null before init).
    [[nodiscard]] vk::PipelineCache GetVkPipelineCache() const noexcept {
        return vk::PipelineCache{raw_driver_cache.load(std::memory_order_acquire)};
    }
    /// Marks the persistent driver `VkPipelineCache` dirty after an external native pass compiles
    /// a new Vulkan pipeline so it gets flushed to disk cleanly.
    void NoteExternalPipelineCompiled() noexcept {
        NoteDriverPipelineCacheDirty();
    }

    /// Closes the pipeline cache on disk (writes what is pending).
    void Sync();

    /// Checks whether the Developer Debug Native Shader bisector epoch changed and, if so,
    /// performs a crash-safe GPU-idle + worker-drained cache flush (retiring old pipelines and
    /// programs instead of freeing them immediately so concurrent GXWorkers can never hit UAF).
    /// Returns true when a flush occurred. Cost when unchanged: 1 relaxed atomic load (0.000 ms).
    bool FlushForLiveShaderBisect();

    /// Makes what the GPU wrote over a range readable by the CPU (the rasterizer's ReadMemory):
    /// for programs the game copies into place with the GPU.
    void SetProgramMemorySync(std::function<void(VAddr, u64)> sync) {
        program_memory_sync = std::move(sync);
    }
    /// GPU command thread: before reading program code, the GPU's writes there (a copy into place
    /// queued before the draw) are waited for.
    void SetProgramWriteSync(std::function<void(VAddr, u64)> sync) {
        program_write_sync = std::move(sync);
    }

    /// `indirect`: the draw's arguments are in memory (never skipped while compiling).
    const GraphicsPipeline* GetGraphicsPipeline(const DrawIndirectParams params = {},
                                                const PreparedDraw* prepared = nullptr,
                                                bool indirect = false);

    /// Phase 4.1: Thread-safe lock-free graphics PSO selection for `GXWorker:1..5` and Stage B.
    /// Hits `MtFastPsoTable` in O(1) via atomic raw pointers (0 LOCK XADD, 0 shared Program::info
    /// mutations), populating `worker_state.bound_stage_infos` and `worker_state.vsharps`.
    /// Cold misses fall back safely to `PrepareGraphicsPipeline` + `graphics_pipelines_mutex`
    /// (and optional synchronous `compile_fallback_mutex` when `allow_compile_fallback` is true).
    enum class MtPsoFailKind : u8 {
        None = 0,
        SigMiss = 1,
        SpecMiss = 2,
    };
    const GraphicsPipeline* SelectGraphicsPipelineMt(const Gcn::Regs& regs,
                                                     MtWorkerPsoState& worker_state,
                                                     DrawIndirectParams params = {},
                                                     bool indirect = false,
                                                     bool allow_compile_fallback = false,
                                                     MtPsoFailKind* out_fail_kind = nullptr);

    /// Worker side of draw preparation: selects the pipeline key for `sel.regs` without
    /// creating anything. False when a program or permutation does not exist yet.
    bool PrepareGraphicsPipeline(PipelineSelection& sel);

    /// GPU-thread side: the pipeline for a prepared draw after checking that registers and
    /// flattened user data match; null to take the regular path.
    const GraphicsPipeline* TryPreparedPipeline(const PreparedDraw& prepared);

    /// The prepared draw the last GetGraphicsPipeline used, or null (regular path).
    [[nodiscard]] const PreparedDraw* UsedPrepared() const noexcept {
        return used_prepared;
    }

    /// Consumes the vertex stream V#s already fetched during `TryFastSelect` (`MatchesInPlace`)
    /// for `pipeline`, avoiding a second vertex-table read in `Rasterizer::PostDraw`.
    bool ConsumeFastVsharps(
        const GraphicsPipeline* pipeline,
        boost::container::static_vector<Gcn::Buffer, Shader::NUM_BUFFERS>& out) noexcept;
    const boost::container::static_vector<Gcn::Buffer, Shader::NUM_BUFFERS>* PeekFastVsharps(
        const GraphicsPipeline* pipeline, u64* out_gen = nullptr) noexcept;

    /// Stage 3B-2: O(1) lookup of a cached graphics pipeline by its dense 12-bit `NativePsoId`.
    [[nodiscard]] const GraphicsPipeline* LookupPipelineByPsoId(u16 pso_id) const noexcept;

    const ComputePipeline* GetComputePipeline();

    /// A stage's translation: its Info, module, fetch shader, permutation hash, spec digest, and
    /// per-permutation pure-cube sampler mask.
    using Result = std::tuple<const Shader::Info*, vk::ShaderModule,
                              std::optional<Shader::Gcn::FetchShaderData>, u64, u64, u16>;
    Result GetProgram(PipelineSelection& sel, Shader::HwStage stage, Shader::SwStage l_stage,
                      const Shader::ShaderParams& params, Shader::Backend::Bindings& binding,
                      Program* direct_program = nullptr);

    static std::string GetShaderName(Shader::HwStage stage, u64 hash,
                                     std::optional<size_t> perm = {});

    auto& GetProfile() const {
        return profile;
    }

    /// Full-game multi-threaded shader & PSO pre-baker ("0% -> 100%" from dvdroot_ps4/shader/*.shaderbnd.dcx).
    int BakeAllGameShaders(const std::filesystem::path& game_dir);

    /// True while startup full boot-splash precompilation is scheduled or still running.
    [[nodiscard]] bool IsBootBakePending() const noexcept {
        return boot_bake_pending.load(std::memory_order_acquire);
    }
    /// True once startup `WarmUp()` (and optional boot pre-bake) has completed.
    [[nodiscard]] bool IsPrewarmDone() const noexcept {
        return prewarm_done.load(std::memory_order_acquire);
    }

    /// Lock-free status line for stall diagnostics while async startup WarmUp() is still running.
    std::string DescribePrewarmStatus() const;
    /// OS thread ID of `bb:PsoPrewarm` while active (0 once prewarm finishes).
    [[nodiscard]] u32 PrewarmTid() const noexcept {
        return prewarm_tid.load(std::memory_order_acquire);
    }

private:
    bool RefreshGraphicsKey(PipelineSelection& sel);
    bool RefreshGraphicsStages(PipelineSelection& sel);
    bool RefreshComputeKey();
    Result LookUpProgram(PipelineSelection& sel, const Shader::RuntimeInfo& runtime_info,
                         const Shader::ShaderParams& params, Shader::Backend::Bindings& binding,
                         Shader::HwStage hw_stage, const Program* direct_program = nullptr);

    void DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage, size_t perm_idx,
                    std::string_view ext);
    vk::ShaderModule CompileModule(Shader::Info& info, const Shader::RuntimeInfo& runtime_info,
                                   std::span<const u32> code, size_t perm_idx,
                                   Shader::Backend::Bindings& binding,
                                   Shader::StageSpecialization* out_spec = nullptr,
                                   u64* out_spec_digest = nullptr);
    vk::ShaderModule CompileModuleRaw(Shader::Pools& use_pools, Shader::Info& info,
                                      const Shader::RuntimeInfo& runtime_info,
                                      std::span<const u32> code, size_t perm_idx,
                                      Shader::Backend::Bindings& binding,
                                      std::vector<u32>* out_raw_spv, std::vector<u32>* out_opt_spv,
                                      bool runtime_fast_opt = false,
                                      Shader::StageSpecialization* out_spec = nullptr,
                                      u64* out_spec_digest = nullptr);
    const Shader::RuntimeInfo& BuildRuntimeInfo(PipelineSelection& sel, Shader::HwStage stage,
                                                Shader::SwStage l_stage);

    // The pipeline cache on disk (pipeline_store.cpp).
    void WarmUp();
    bool InitDriverPipelineCache(bool load_from_store, size_t* loaded_bytes = nullptr);
    bool AllowBackgroundDriverCacheSave() const noexcept;
    void WaitCompilerIdle();
    void SaveDriverPipelineCache();
    void NoteDriverPipelineCacheDirty();
    void SaveProfile();
    void DropPreloaded();
    bool HasValidBootBakeStamp() const;
    void SaveBootBakeStamp() const;
    bool ShouldRunBootBake(std::filesystem::path& out_game_dir) const;
    int BakeAllGameShadersImpl(const std::filesystem::path& game_dir, bool close_store,
                               bool report_boot_ui);
#ifdef _WIN32
    /// Spawns a resilient `--bake-shaders` helper process on Windows so fatal driver compiler
    /// faults (e.g. Blackwell nvgpucomp64.dll 0xC0000409 __fastfail, refs #31) can quarantine
    /// the crashing PSO hash and resume cleanly without terminating the game.
    bool RunWin32ChildBootBake(const std::filesystem::path& game_dir);
#else
    /// Spawns a short-lived multi-arena `--bake-shaders` helper process on Linux (bypassing
    /// the guest-runtime `mallopt(M_ARENA_MAX, 1)` single-arena glibc lock for ~25-30x faster
    /// 24-thread SPIRV-Tools compilation and zero parent brk heap bloat).
    bool RunLinuxChildBootBake(const std::filesystem::path& game_dir);
#endif

    const Instance& instance;
    Scheduler& scheduler;
    BbCp::CommandProcessor* liverpool;
    DescriptorHeap desc_heap;
    vk::UniquePipelineCache pipeline_cache;
    std::atomic<VkPipelineCache> raw_driver_cache{VK_NULL_HANDLE};
    Shader::Profile profile{};
    Shader::Pools pools;
    tsl::robin_map<size_t, std::unique_ptr<Program>> program_cache;
    std::vector<std::unique_ptr<Shader::Info>> retired_info_templates;
    std::vector<std::unique_ptr<GraphicsPipeline>> retired_bisect_graphics;
    std::vector<std::unique_ptr<ComputePipeline>> retired_bisect_computes;
    std::vector<std::unique_ptr<Program>> retired_bisect_programs;
    u64 seen_native_bisect_epoch = 0u;
    std::function<void(VAddr, u64)> program_memory_sync;
    std::function<void(VAddr, u64)> program_write_sync;
    /// Program addresses synchronized without making them whole, and when (GPU command thread).
    std::unordered_map<VAddr, std::chrono::steady_clock::time_point> program_sync_tried;
    bool ProgramDecodes(const Shader::ShaderParams& params, Shader::HwStage stage);
    bool LooksLikeProgram(const u32* code, Shader::HwStage stage, bool may_sync);
    bool SyncProgramMemory(VAddr address, u64 size);
    /// Exclusive for program/permutation insertions, shared for worker lookups.
    std::shared_mutex programs_mutex;
    const PreparedDraw* used_prepared = nullptr;
    const GraphicsPipeline* last_graphics_pipeline = nullptr;
    tsl::robin_map<ComputePipelineKey, std::unique_ptr<ComputePipeline>> compute_pipelines;
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>> graphics_pipelines;
    mutable std::shared_mutex graphics_pipelines_mutex;
    std::mutex compile_fallback_mutex;
    PipelineSelection sel{}; ///< GPU thread selection state
    ComputePipelineKey compute_key{};

    /// BB_ASYNC_PIPELINES: a new graphics pipeline of a pass drawn every frame is compiled on
    /// worker threads (PipelineCompiler) while its draws go without it for a frame or two,
    /// instead of the game standing still for the driver (18 ms a pipeline on a GTX 1060, 1-4 s
    /// hitches on a first session). Other passes (one-time renders) compile at once.
    struct PendingPipeline;
    struct AsyncSpvJob;
    struct AutoBakeReadyStage;
    /// Per render target (its address): the frames in a row draws went to it.
    struct TargetStreak {
        u32 last_frame = ~0u;
        u32 frames = 0;
    };
    void NoteDrawTarget(const Gcn::Regs& regs);
    bool AsyncSkippable(const PipelineSelection& sel, bool indirect);
    const GraphicsPipeline* CompileInBackground(const PipelineSelection& sel);
    const GraphicsPipeline* FinishPipeline(const GraphicsPipelineKey& key, PendingPipeline& job);
    void DrainCompletedAsyncSpvJobs();
    bool QueueAsyncSpvJob(DrawIndirectParams params, bool indirect);
    Result GetProgramAsyncWorker(PipelineSelection& sel, Shader::HwStage hw_stage,
                                 Shader::SwStage sw_stage, const Shader::ShaderParams& params,
                                 Shader::Backend::Bindings& binding);
    void StartBackgroundAutoBake();
    void StopBackgroundAutoBake();
    void DrainAutoBakeReadyStages();
    tsl::robin_map<GraphicsPipelineKey, std::shared_ptr<PendingPipeline>> pending_graphics;
    tsl::robin_map<u64, std::shared_ptr<AsyncSpvJob>> pending_spv_jobs;
    std::unordered_set<u64> failed_spv_sigs;
    std::mutex async_spv_mutex;
    std::vector<std::shared_ptr<AsyncSpvJob>> completed_spv_jobs;
    std::atomic<bool> has_completed_spv{false};
    std::mutex autobake_mutex;
    std::vector<std::shared_ptr<AutoBakeReadyStage>> autobake_ready;
    std::atomic<bool> autobake_has_ready{false};
    std::atomic<bool> autobake_stop{false};
    std::thread autobake_thread;
    u32 last_autobake_drain_frame = ~0u;
    std::unordered_map<u64, TargetStreak> target_streaks;

    /// Block 4 (BB_FAST_SELECT, default on): 2,048-entry (512 sets x 4 ways) direct Stage A
    /// graphics pipeline selection cache keyed on the ~25-40 selection-relevant register words
    /// plus zero-allocation in-place stage specialization verification. BB_FAST_SELECT_VERIFY=1
    /// cross-checks every hit against full selection.
    struct FastSelect;
    std::unique_ptr<FastSelect> fast;
    struct MtFastPsoTable;
    std::unique_ptr<MtFastPsoTable> mt_fast;
    const GraphicsPipeline* SelectGraphicsPipelineFull(const DrawIndirectParams params,
                                                       bool indirect);
    const GraphicsPipeline* TryFastSelect(const DrawIndirectParams& params);
    void CommitFastSelect(const GraphicsPipeline* pipeline, const DrawIndirectParams& params);
    void NoteFastProgram(Program* program, Shader::HwStage hw_stage, Shader::SwStage sw_stage,
                         VAddr pgm_base, u64 shader_hash, size_t perm_idx);
    void PrintFastSelectStats();
    void InvalidateFastSelect();
    u64 last_target = 0;
    u64 last_target_quick_key = ~0ull;
    u32 last_target_frame = ~0u;
    u32 stats_frame = ~0u;
    u64 last_frame_draws = 0;
    u32 stats_printed = 0;
    u64 async_started = 0, async_skipped = 0, async_waited = 0; ///< statistics
    std::atomic<bool> driver_cache_dirty{false};
    std::atomic<bool> driver_cache_save_inflight{false};
    std::mutex driver_cache_save_mutex;
    std::thread driver_cache_save_thread;
    u32 last_driver_cache_save_sec = 0;
    std::atomic<bool> prewarm_done{false};
    std::atomic<bool> prewarm_cancel{false};
    std::atomic<bool> boot_bake_pending{false};
    std::filesystem::path boot_bake_game_dir;
    std::atomic<u32> prewarm_phase{0};
    std::atomic<u32> prewarm_done_items{0};
    std::atomic<u32> prewarm_total_items{0};
    std::atomic<u32> prewarm_tid{0};
    std::atomic<u64> prewarm_start_ns{0};
    std::mutex prewarm_join_mutex;
    std::thread prewarm_thread;
    std::function<void()> post_warmup_cb;
    bool prewarm_started = false;
    std::unique_ptr<PipelineCompiler> compiler; ///< last: its threads are joined first
};

} // namespace Vulkan
