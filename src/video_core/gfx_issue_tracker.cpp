// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <fmt/format.h>

#include "common/logging/log.h"
#include "common/thread.h"
#include "video_core/gfx_issue_tracker.h"

namespace GfxDebug {

namespace {

constexpr size_t MaxIssues = 1024;
constexpr size_t MaxRecentMessages = 8;
constexpr size_t MaxMessageLength = 512;
constexpr size_t MaxFlaggedDraws = 256;
constexpr size_t MaxFlaggedShaders = 4096;
constexpr size_t MaxIssuesPerShader = 8;
constexpr u32 MaxTrackedScopes = 16;
constexpr u64 FullDetailOccurrences = 4;

struct ThreadContext {
    std::array<const SourceLoc*, MaxTrackedScopes> scopes{};
    u32 depth{};
    u32 draw_frame{};
    u32 draw_index{};
    bool draw_active{};
    bool draw_compute{};
    u64 draw_flag_serial{};
    std::array<u64, 8> draw_issue_ids{};
    u32 draw_issue_count{};
    std::array<u64, StageSlots> stage_hashes{};
    u64 compiling_shader{};
    u32 log_suppression{};
};

thread_local ThreadContext thread_context;

struct State {
    std::mutex mutex;
    std::vector<Issue> issues;
    std::vector<u32> last_message_frame;
    std::unordered_map<u64, size_t> index;
    std::unordered_set<u64> muted_ids;
    std::deque<FlaggedDraw> flagged_draws;
    std::unordered_map<u64, std::vector<u64>> flagged_shaders;
    u64 draw_serial{};
    u32 overflow{};
    u64 total_reports{};
    u32 error_serial{};
    std::atomic<u32> frame{0};
    std::atomic<bool> paused{false};
    std::atomic<bool> capture_logs{false};
    std::atomic<bool> has_flagged_shaders{false};
    std::atomic<u32> draws_current{0};
    std::atomic<u32> draws_last{0};
    std::atomic<u32> flagged_current{0};
    std::atomic<u32> flagged_last{0};
    std::atomic<u64> flagged_total{0};
    std::atomic<u32> dropped_draws_current{0};
    std::atomic<u32> dropped_draws_last{0};
    std::atomic<u64> dropped_draws_total{0};
};

State& GetState() {
    static State* const state = new State;
    return *state;
}

u64 HashSite(std::string_view file, int line, std::string_view key) {
    constexpr u64 prime = 0x100000001b3ull;
    u64 hash = 0xcbf29ce484222325ull;
    const auto mix = [&hash](std::string_view text) {
        for (const unsigned char c : text) {
            hash = (hash ^ c) * prime;
        }
    };
    mix(file);
    hash = (hash ^ static_cast<u64>(line)) * prime;
    mix(key);
    return hash;
}

FlaggedDraw* FindDrawEntry(State& state, u64 serial) {
    if (serial == 0 || state.flagged_draws.empty()) {
        return nullptr;
    }
    const u64 first = state.flagged_draws.front().serial;
    if (serial < first || serial - first >= state.flagged_draws.size()) {
        return nullptr;
    }
    return &state.flagged_draws[serial - first];
}

FlaggedDraw& EnsureDrawEntry(State& state, ThreadContext& context, u32 frame) {
    if (FlaggedDraw* existing = FindDrawEntry(state, context.draw_flag_serial)) {
        return *existing;
    }
    FlaggedDraw& entry = state.flagged_draws.emplace_back();
    entry.serial = ++state.draw_serial;
    entry.frame = frame;
    entry.draw_index = context.draw_index;
    entry.compute = context.draw_compute;
    entry.stage_hashes = context.stage_hashes;
    context.draw_flag_serial = entry.serial;
    state.flagged_current.fetch_add(1, std::memory_order_relaxed);
    state.flagged_total.fetch_add(1, std::memory_order_relaxed);
    while (state.flagged_draws.size() > MaxFlaggedDraws) {
        state.flagged_draws.pop_front();
    }
    return state.flagged_draws.back();
}

void AttributeToDraw(State& state, ThreadContext& context, Issue& issue, u32 frame) {
    for (u32 i = 0; i < context.draw_issue_count; ++i) {
        if (context.draw_issue_ids[i] == issue.id) {
            return;
        }
    }
    if (context.draw_issue_count < context.draw_issue_ids.size()) {
        context.draw_issue_ids[context.draw_issue_count++] = issue.id;
    }
    ++issue.affected_draws;
    FlaggedDraw& entry = EnsureDrawEntry(state, context, frame);
    ++entry.total_issues;
    if (entry.issue_count < MaxDrawIssues) {
        entry.issue_ids[entry.issue_count++] = issue.id;
    }
}

struct TouchResult {
    u64 id;
    bool wants_message;
};

TouchResult Touch(Severity severity, Category category, Source source, std::string_view file,
                  int line, std::string_view func, std::string_view key,
                  std::string_view signature) {
    State& state = GetState();
    if (state.paused.load(std::memory_order_relaxed)) {
        return {0, false};
    }
    const u32 frame = state.frame.load(std::memory_order_relaxed);
    const u64 id = HashSite(file, line, key);
    ThreadContext& context = thread_context;

    std::scoped_lock lock{state.mutex};
    ++state.total_reports;

    const auto [it, inserted] = state.index.try_emplace(id, state.issues.size());
    if (inserted) {
        if (state.issues.size() >= MaxIssues) {
            state.index.erase(it);
            ++state.overflow;
            return {id, false};
        }
        Issue& created = state.issues.emplace_back();
        state.last_message_frame.push_back(frame);
        created.id = id;
        created.severity = severity;
        created.category = category;
        created.source = source;
        created.muted = state.muted_ids.contains(id);
        created.file = file;
        created.line = line;
        created.func = func;
        created.signature = signature;
        created.first_frame = frame;
        if (severity == Severity::Error && !created.muted) {
            ++state.error_serial;
        }
    }

    const size_t slot = it->second;
    Issue& issue = state.issues[slot];
    if (source == Source::Detector) {
        issue.source = Source::Detector;
    }
    if (severity > issue.severity) {
        issue.severity = severity;
        if (severity == Severity::Error && !issue.muted) {
            ++state.error_serial;
        }
    }
    ++issue.count;
    if (inserted || issue.last_frame != frame) {
        ++issue.frames_seen;
    }
    issue.last_frame = frame;
    issue.draw_index = context.draw_active ? context.draw_index : 0;
    issue.stage_hashes = context.draw_active ? context.stage_hashes : std::array<u64, StageSlots>{};

    issue.scope_count = 0;
    const u32 tracked = std::min(context.depth, MaxTrackedScopes);
    for (u32 i = tracked; i > 0 && issue.scope_count < MaxScopeDepth; --i) {
        issue.scopes[issue.scope_count++] = *context.scopes[i - 1];
    }

    if (severity != Severity::Notice && !issue.muted) {
        if (context.draw_active) {
            AttributeToDraw(state, context, issue, frame);
        }
        const bool known_shader = state.flagged_shaders.contains(context.compiling_shader);
        if (context.compiling_shader != 0 && category != Category::Validation &&
            (known_shader || state.flagged_shaders.size() < MaxFlaggedShaders)) {
            auto& ids = state.flagged_shaders[context.compiling_shader];
            if (ids.size() < MaxIssuesPerShader && std::ranges::find(ids, id) == ids.end()) {
                ids.push_back(id);
            }
            state.has_flagged_shaders.store(true, std::memory_order_relaxed);
        }
    }

    const bool wants_message =
        inserted || issue.count <= FullDetailOccurrences || state.last_message_frame[slot] != frame;
    if (wants_message) {
        state.last_message_frame[slot] = frame;
    }
    return {id, wants_message};
}

void StoreMessage(u64 id, std::string message, std::string thread) {
    if (message.size() > MaxMessageLength) {
        message.resize(MaxMessageLength);
        message += "...";
    }
    State& state = GetState();
    std::scoped_lock lock{state.mutex};
    const auto it = state.index.find(id);
    if (it == state.index.end()) {
        return;
    }
    Issue& issue = state.issues[it->second];
    auto& recent = issue.recent_messages;
    if (std::ranges::find(recent, message) == recent.end()) {
        if (recent.size() >= MaxRecentMessages) {
            recent.erase(recent.begin());
        }
        recent.push_back(message);
    }
    issue.message = std::move(message);
    issue.thread = std::move(thread);
}

bool IsGraphicsSource(std::string_view file) {
    return file.find("video_core") != std::string_view::npos ||
           file.find("shader_recompiler") != std::string_view::npos;
}

bool ClassifyLogClass(Common::Log::Class log_class, Category& category) {
    using Class = Common::Log::Class;
    switch (log_class) {
    case Class::Render_Recompiler:
        category = Category::Shader;
        return true;
    case Class::Render:
    case Class::Render_Vulkan:
        category = Category::Renderer;
        return true;
    case Class::Lib_GnmDriver:
        category = Category::Gnm;
        return true;
    case Class::Lib_VideoOut:
        category = Category::Present;
        return true;
    default:
        return false;
    }
}

void OnLogMessage(Common::Log::Class log_class, Common::Log::Level level, std::string_view file,
                  int line, std::string_view func, std::string_view message) {
    using Level = Common::Log::Level;
    State& state = GetState();
    if (level < Level::Warning || level == Level::Off ||
        !state.capture_logs.load(std::memory_order_relaxed) ||
        thread_context.log_suppression != 0) {
        return;
    }
    Category category{};
    if (!ClassifyLogClass(log_class, category)) {
        if (level != Level::Critical || !IsGraphicsSource(file)) {
            return;
        }
        category = Category::Renderer;
    }
    Severity severity = level == Level::Warning ? Severity::Warning : Severity::Error;
    const bool is_driver_log = log_class == Common::Log::Class::Lib_GnmDriver ||
                               log_class == Common::Log::Class::Lib_VideoOut;
    if (is_driver_log && message.find("STUBBED") != std::string_view::npos) {
        severity = Severity::Notice;
    }
    const auto touched = Touch(severity, category, Source::Log, file, line, func, {}, {});
    if (touched.wants_message) {
        StoreMessage(touched.id, std::string{message}, Common::GetCurrentThreadName());
    }
}

struct LogObserverRegistration {
    LogObserverRegistration() {
        Common::Log::SetMessageObserver(&OnLogMessage);
    }
};

const LogObserverRegistration log_observer_registration;

} // Anonymous namespace

void VReport(Severity severity, Category category, SourceLoc origin, std::string_view key,
             fmt::string_view format, fmt::format_args args) {
    const auto touched = Touch(severity, category, Source::Detector, origin.file, origin.line,
                               origin.func, key, origin.signature ? origin.signature : "");
    if (touched.wants_message) {
        StoreMessage(touched.id, fmt::vformat(format, args), Common::GetCurrentThreadName());
    }
}

void ReportValidation(Severity severity, SourceLoc fallback_origin, std::string_view message_id,
                      std::string_view message) {
    if (!GetState().capture_logs.load(std::memory_order_relaxed)) {
        return;
    }
    const ThreadContext& context = thread_context;
    SourceLoc origin = fallback_origin;
    if (context.depth != 0) {
        origin = *context.scopes[std::min(context.depth, MaxTrackedScopes) - 1];
    }
    const auto touched = Touch(severity, Category::Validation, Source::Log, origin.file,
                               origin.line, origin.func, message_id, {});
    if (touched.wants_message) {
        StoreMessage(touched.id, fmt::format("{}: {}", message_id, message),
                     Common::GetCurrentThreadName());
    }
}

void PushScope(const SourceLoc* loc) noexcept {
    ThreadContext& context = thread_context;
    if (context.depth < MaxTrackedScopes) {
        context.scopes[context.depth] = loc;
    }
    ++context.depth;
}

void PopScope() noexcept {
    ThreadContext& context = thread_context;
    if (context.depth != 0 && --context.depth == 0) {
        context.draw_active = false;
        context.draw_flag_serial = 0;
        context.draw_issue_count = 0;
        context.stage_hashes.fill(0);
    }
}

void BeginDraw(bool compute) {
    State& state = GetState();
    ThreadContext& context = thread_context;
    const u32 frame = state.frame.load(std::memory_order_relaxed);
    if (context.draw_frame != frame) {
        context.draw_frame = frame;
        context.draw_index = 0;
    }
    ++context.draw_index;
    context.draw_active = true;
    context.draw_compute = compute;
    context.draw_flag_serial = 0;
    context.draw_issue_count = 0;
    context.stage_hashes.fill(0);
    state.draws_current.fetch_add(1, std::memory_order_relaxed);
}

void NoteStage(u32 stage_index, u64 hash) {
    if (stage_index >= StageSlots) {
        return;
    }
    State& state = GetState();
    ThreadContext& context = thread_context;
    context.stage_hashes[stage_index] = hash;

    const bool has_entry = context.draw_flag_serial != 0;
    const bool check_shader = hash != 0 && context.draw_active &&
                              state.has_flagged_shaders.load(std::memory_order_relaxed);
    if (!has_entry && !check_shader) {
        return;
    }
    std::scoped_lock lock{state.mutex};
    if (check_shader) {
        const auto shader = state.flagged_shaders.find(hash);
        if (shader != state.flagged_shaders.end()) {
            const u32 frame = state.frame.load(std::memory_order_relaxed);
            for (const u64 id : shader->second) {
                const auto issue_it = state.index.find(id);
                if (issue_it == state.index.end()) {
                    continue;
                }
                Issue& issue = state.issues[issue_it->second];
                if (!issue.muted) {
                    AttributeToDraw(state, context, issue, frame);
                }
            }
        }
    }
    if (FlaggedDraw* entry = FindDrawEntry(state, context.draw_flag_serial)) {
        entry->stage_hashes = context.stage_hashes;
    }
}

void CountDroppedDraw() {
    State& state = GetState();
    state.dropped_draws_current.fetch_add(1, std::memory_order_relaxed);
    state.dropped_draws_total.fetch_add(1, std::memory_order_relaxed);
}

void OnFrameFlip(u32 frame) {
    State& state = GetState();
    state.frame.store(frame, std::memory_order_relaxed);
    state.dropped_draws_last.store(
        state.dropped_draws_current.exchange(0, std::memory_order_relaxed),
        std::memory_order_relaxed);
    state.draws_last.store(state.draws_current.exchange(0, std::memory_order_relaxed),
                           std::memory_order_relaxed);
    state.flagged_last.store(state.flagged_current.exchange(0, std::memory_order_relaxed),
                             std::memory_order_relaxed);
}

ScopedShaderCompile::ScopedShaderCompile(u64 shader_hash) noexcept
    : previous{thread_context.compiling_shader} {
    thread_context.compiling_shader = shader_hash;
}

ScopedShaderCompile::~ScopedShaderCompile() {
    thread_context.compiling_shader = previous;
}

ScopedLogSuppression::ScopedLogSuppression() noexcept {
    ++thread_context.log_suppression;
}

ScopedLogSuppression::~ScopedLogSuppression() {
    --thread_context.log_suppression;
}

Summary GetSummary() {
    State& state = GetState();
    Summary summary;
    summary.frame = state.frame.load(std::memory_order_relaxed);
    summary.draws_last_frame = state.draws_last.load(std::memory_order_relaxed);
    summary.flagged_draws_last_frame = state.flagged_last.load(std::memory_order_relaxed);
    summary.flagged_draws_total = state.flagged_total.load(std::memory_order_relaxed);
    summary.dropped_draws_last_frame = state.dropped_draws_last.load(std::memory_order_relaxed);
    summary.dropped_draws_total = state.dropped_draws_total.load(std::memory_order_relaxed);
    summary.paused = state.paused.load(std::memory_order_relaxed);

    std::scoped_lock lock{state.mutex};
    summary.overflow = state.overflow;
    summary.error_serial = state.error_serial;
    summary.total_reports = state.total_reports;
    for (const Issue& issue : state.issues) {
        if (issue.muted) {
            ++summary.muted;
            continue;
        }
        const bool live =
            summary.frame - std::min(summary.frame, issue.last_frame) <= LiveWindowFrames;
        switch (issue.severity) {
        case Severity::Error:
            ++summary.errors;
            summary.live_errors += live;
            break;
        case Severity::Warning:
            ++summary.warnings;
            summary.live_warnings += live;
            break;
        case Severity::Notice:
            ++summary.notices;
            break;
        }
    }
    return summary;
}

std::vector<Issue> Snapshot() {
    State& state = GetState();
    std::scoped_lock lock{state.mutex};
    return state.issues;
}

std::vector<FlaggedDraw> SnapshotDraws() {
    State& state = GetState();
    std::scoped_lock lock{state.mutex};
    return {state.flagged_draws.begin(), state.flagged_draws.end()};
}

void Clear() {
    State& state = GetState();
    std::scoped_lock lock{state.mutex};
    state.issues.clear();
    state.last_message_frame.clear();
    state.index.clear();
    state.flagged_draws.clear();
    state.flagged_shaders.clear();
    state.has_flagged_shaders.store(false, std::memory_order_relaxed);
    state.overflow = 0;
    state.total_reports = 0;
    state.draws_current.store(0, std::memory_order_relaxed);
    state.draws_last.store(0, std::memory_order_relaxed);
    state.flagged_current.store(0, std::memory_order_relaxed);
    state.flagged_last.store(0, std::memory_order_relaxed);
    state.flagged_total.store(0, std::memory_order_relaxed);
    state.dropped_draws_current.store(0, std::memory_order_relaxed);
    state.dropped_draws_last.store(0, std::memory_order_relaxed);
    state.dropped_draws_total.store(0, std::memory_order_relaxed);
}

void SetMuted(u64 id, bool muted) {
    State& state = GetState();
    std::scoped_lock lock{state.mutex};
    if (muted) {
        state.muted_ids.insert(id);
    } else {
        state.muted_ids.erase(id);
    }
    if (const auto it = state.index.find(id); it != state.index.end()) {
        state.issues[it->second].muted = muted;
    }
}

void SetPaused(bool paused) {
    GetState().paused.store(paused, std::memory_order_relaxed);
}

void SetCaptureLogs(bool capture) {
    GetState().capture_logs.store(capture, std::memory_order_relaxed);
}

} // namespace GfxDebug
