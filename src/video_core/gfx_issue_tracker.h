// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>
#include <string_view>
#include <vector>
#include <fmt/base.h>

#include "common/types.h"

namespace GfxDebug {

enum class Severity : u8 {
    Notice,
    Warning,
    Error,
};

enum class Category : u8 {
    DrawDropped,
    IncorrectDraw,
    Shader,
    Pipeline,
    Texture,
    RenderTarget,
    Buffer,
    Validation,
    Renderer,
    Gnm,
    Present,
    Count,
};

enum class Source : u8 {
    Detector,
    Log,
};

struct SourceLoc {
    const char* file;
    int line;
    const char* func;
    const char* signature = nullptr;
};

constexpr u32 MaxScopeDepth = 6;
constexpr u32 StageSlots = 6;
constexpr u32 MaxDrawIssues = 6;
constexpr u32 LiveWindowFrames = 120;

struct Issue {
    u64 id{};
    Severity severity{};
    Category category{};
    Source source{};
    bool muted{};
    std::string file;
    int line{};
    std::string func;
    std::string signature;
    std::string message;
    std::vector<std::string> recent_messages;
    std::string thread;
    u64 count{};
    u64 affected_draws{};
    u32 first_frame{};
    u32 last_frame{};
    u32 frames_seen{};
    u32 draw_index{};
    std::array<u64, StageSlots> stage_hashes{};
    std::array<SourceLoc, MaxScopeDepth> scopes{};
    u32 scope_count{};
};

struct FlaggedDraw {
    u64 serial{};
    u32 frame{};
    u32 draw_index{};
    bool compute{};
    std::array<u64, StageSlots> stage_hashes{};
    std::array<u64, MaxDrawIssues> issue_ids{};
    u32 issue_count{};
    u32 total_issues{};
};

struct Summary {
    u32 frame{};
    u32 errors{};
    u32 warnings{};
    u32 notices{};
    u32 live_errors{};
    u32 live_warnings{};
    u32 muted{};
    u32 overflow{};
    u32 error_serial{};
    u32 draws_last_frame{};
    u32 flagged_draws_last_frame{};
    u64 flagged_draws_total{};
    u32 dropped_draws_last_frame{};
    u64 dropped_draws_total{};
    u64 total_reports{};
    bool paused{};
};

void VReport(Severity severity, Category category, SourceLoc origin, std::string_view key,
             fmt::string_view format, fmt::format_args args);

template <typename... Args>
void Report(Severity severity, Category category, SourceLoc origin,
            fmt::format_string<Args...> format, Args&&... args) {
    VReport(severity, category, origin, {}, format, fmt::make_format_args(args...));
}

template <typename... Args>
void ReportKeyed(Severity severity, Category category, SourceLoc origin, std::string_view key,
                 fmt::format_string<Args...> format, Args&&... args) {
    VReport(severity, category, origin, key, format, fmt::make_format_args(args...));
}

void ReportValidation(Severity severity, SourceLoc fallback_origin, std::string_view message_id,
                      std::string_view message);

void PushScope(const SourceLoc* loc) noexcept;
void PopScope() noexcept;

void BeginDraw(bool compute = false);
void NoteStage(u32 stage_index, u64 hash);
void CountDroppedDraw();
void OnFrameFlip(u32 frame);

class ScopedLocation {
public:
    explicit ScopedLocation(const SourceLoc& loc) noexcept {
        PushScope(&loc);
    }
    ~ScopedLocation() {
        PopScope();
    }
    ScopedLocation(const ScopedLocation&) = delete;
    ScopedLocation& operator=(const ScopedLocation&) = delete;
};

class ScopedShaderCompile {
public:
    explicit ScopedShaderCompile(u64 shader_hash) noexcept;
    ~ScopedShaderCompile();
    ScopedShaderCompile(const ScopedShaderCompile&) = delete;
    ScopedShaderCompile& operator=(const ScopedShaderCompile&) = delete;

private:
    u64 previous;
};

class ScopedLogSuppression {
public:
    ScopedLogSuppression() noexcept;
    ~ScopedLogSuppression();
    ScopedLogSuppression(const ScopedLogSuppression&) = delete;
    ScopedLogSuppression& operator=(const ScopedLogSuppression&) = delete;
};

Summary GetSummary();
std::vector<Issue> Snapshot();
std::vector<FlaggedDraw> SnapshotDraws();
void Clear();
void SetMuted(u64 id, bool muted);
void SetPaused(bool paused);
void SetCaptureLogs(bool capture);

} // namespace GfxDebug

#define GFX_CONCAT_IMPL(a, b) a##b
#define GFX_CONCAT(a, b) GFX_CONCAT_IMPL(a, b)

#define GFX_ISSUE(severity, category, ...)                                                         \
    GfxDebug::Report(GfxDebug::Severity::severity, GfxDebug::Category::category,                   \
                     GfxDebug::SourceLoc{__FILE__, __LINE__, __func__,                             \
                                         "GFX_ISSUE(" #severity ", " #category ", " #__VA_ARGS__   \
                                         ")"},                                                     \
                     __VA_ARGS__)

#define GFX_ISSUE_KEYED(severity, category, key, ...)                                              \
    GfxDebug::ReportKeyed(GfxDebug::Severity::severity, GfxDebug::Category::category,              \
                          GfxDebug::SourceLoc{__FILE__, __LINE__, __func__,                        \
                                              "GFX_ISSUE_KEYED(" #severity ", " #category          \
                                              ", " #key ", " #__VA_ARGS__ ")"},                    \
                          key, __VA_ARGS__)

#define GFX_SCOPE()                                                                                \
    static constexpr GfxDebug::SourceLoc GFX_CONCAT(gfx_scope_loc_, __LINE__){                     \
        __FILE__, __LINE__, __func__, "GFX_SCOPE"};                                                \
    const GfxDebug::ScopedLocation GFX_CONCAT(gfx_scope_,                                          \
                                              __LINE__)(GFX_CONCAT(gfx_scope_loc_, __LINE__))
