//  SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
//  SPDX-License-Identifier: GPL-2.0-or-later

#include "gfx_issues.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include "common.h"
#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "core/debug_state.h"
#include "core/devtools/options.h"

using namespace ImGui;

namespace Core::Devtools::Widget {

namespace {

using GfxDebug::Category;
using GfxDebug::FlaggedDraw;
using GfxDebug::Issue;
using GfxDebug::Severity;
using GfxDebug::Source;
using GfxDebug::Summary;

static_assert(GfxDebug::StageSlots == Shader::MaxStageTypes);
static_assert(static_cast<u32>(Shader::SwStage::Fragment) == 0 &&
              static_cast<u32>(Shader::SwStage::TessellationControl) == 1 &&
              static_cast<u32>(Shader::SwStage::TessellationEval) == 2 &&
              static_cast<u32>(Shader::SwStage::Vertex) == 3 &&
              static_cast<u32>(Shader::SwStage::Geometry) == 4 &&
              static_cast<u32>(Shader::SwStage::Compute) == 5);

const ImVec4 ErrorColor{1.0f, 0.35f, 0.35f, 1.0f};
const ImVec4 WarningColor{1.0f, 0.65f, 0.2f, 1.0f};
const ImVec4 NoticeColor{0.65f, 0.65f, 0.65f, 1.0f};
const ImVec4 HealthyColor{0.35f, 0.85f, 0.45f, 1.0f};
const ImVec4 CommentColor{0.45f, 0.62f, 0.45f, 1.0f};

std::mutex editor_error_mutex;
std::string editor_error;

ImVec4 SeverityColor(Severity severity) {
    switch (severity) {
    case Severity::Error:
        return ErrorColor;
    case Severity::Warning:
        return WarningColor;
    default:
        return NoticeColor;
    }
}

const char* SeverityLabel(Severity severity) {
    switch (severity) {
    case Severity::Error:
        return "ERROR";
    case Severity::Warning:
        return "WARN";
    default:
        return "NOTE";
    }
}

const char* CategoryLabel(Category category) {
    switch (category) {
    case Category::DrawDropped:
        return "Draw dropped";
    case Category::IncorrectDraw:
        return "Incorrect draw";
    case Category::Shader:
        return "Shader";
    case Category::Pipeline:
        return "Pipeline";
    case Category::Texture:
        return "Texture";
    case Category::RenderTarget:
        return "Render target";
    case Category::Buffer:
        return "Buffer";
    case Category::Validation:
        return "Vulkan validation";
    case Category::Renderer:
        return "Renderer";
    case Category::Gnm:
        return "GNM driver";
    case Category::Present:
        return "Present";
    default:
        return "Other";
    }
}

const char* CategoryHint(Category category) {
    switch (category) {
    case Category::DrawDropped:
        return "A draw call was skipped, so geometry is missing from the frame. The message says "
               "why; the shader hashes identify what was being drawn.";
    case Category::IncorrectDraw:
        return "The draw was submitted, but the highlighted code ignores or approximates part of "
               "the guest state, so the result will differ from the console. Fixing it means "
               "implementing the behavior at that code.";
    case Category::Shader:
        return "The shader recompiler hit something it cannot translate yet and carried on with "
               "a substitute. Every draw using this shader is affected: expect wrong colors, "
               "missing effects or corrupted geometry.";
    case Category::Pipeline:
        return "A pipeline could not be built or uses approximated state. Expect missing draws or "
               "wrong blending, depth or culling.";
    case Category::Texture:
        return "A texture was bound with a null, invalid or unsupported description. Expect "
               "black, white or garbled surfaces.";
    case Category::RenderTarget:
        return "A color or depth target is unsupported or mismatched. Expect missing, stretched "
               "or flickering output.";
    case Category::Buffer:
        return "A vertex, index or uniform buffer was missing or unusable. Expect missing or "
               "exploded geometry.";
    case Category::Validation:
        return "The Vulkan validation layer flagged invalid API usage. The location is the "
               "emulator function that was running when the layer complained.";
    case Category::Renderer:
        return "The renderer reported a problem or approximated guest behavior at this line.";
    case Category::Gnm:
        return "The GNM driver HLE reported unsupported or stubbed functionality.";
    case Category::Present:
        return "Something went wrong while flipping or presenting a frame. Expect black frames, "
               "stutter or skipped frames.";
    default:
        return "";
    }
}

const char* StageName(u32 slot) {
    static constexpr std::array<const char*, GfxDebug::StageSlots> names{"PS", "HS", "DS",
                                                                         "VS", "GS", "CS"};
    return slot < names.size() ? names[slot] : "??";
}

std::string FunctionName(const std::string& func) {
    const auto paren = func.find('(');
    if (paren == std::string::npos) {
        return func + "()";
    }
    std::string name = func.substr(0, paren);
    if (const auto space = name.rfind(' '); space != std::string::npos) {
        name = name.substr(space + 1);
    }
    return name + "()";
}

std::string Location(const Issue& issue) {
    return fmt::format("{}:{}", RelativeSourcePath(issue.file), issue.line);
}

std::string ShortLocation(const Issue& issue) {
    const std::string path = RelativeSourcePath(issue.file);
    const auto slash = path.rfind('/');
    return fmt::format("{}:{}", slash == std::string::npos ? path : path.substr(slash + 1),
                       issue.line);
}

std::string FormatCount(u64 count) {
    if (count < 1000) {
        return std::to_string(count);
    }
    if (count < 1000000) {
        return fmt::format("{:.1f}k", static_cast<double>(count) / 1000.0);
    }
    return fmt::format("{:.1f}M", static_cast<double>(count) / 1000000.0);
}

u32 FramesAgo(u32 frame, u32 last_frame) {
    return frame - std::min(frame, last_frame);
}

std::string_view FirstLine(const std::string& text) {
    const auto end = text.find('\n');
    return std::string_view{text}.substr(0, end);
}

bool ContainsNoCase(std::string_view haystack, std::string_view needle) {
    const auto it = std::ranges::search(haystack, needle, [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) ==
               std::tolower(static_cast<unsigned char>(b));
    });
    return !it.empty();
}

bool MatchesSearch(const Issue& issue, std::string_view needle) {
    return ContainsNoCase(issue.message, needle) || ContainsNoCase(issue.file, needle) ||
           ContainsNoCase(issue.func, needle) ||
           ContainsNoCase(CategoryLabel(issue.category), needle);
}

bool HasStageHashes(const std::array<u64, GfxDebug::StageSlots>& hashes) {
    return std::ranges::any_of(hashes, [](u64 hash) { return hash != 0; });
}

std::string StageSummary(const std::array<u64, GfxDebug::StageSlots>& hashes) {
    std::string text;
    for (u32 slot = 0; slot < GfxDebug::StageSlots; ++slot) {
        if (hashes[slot] == 0) {
            continue;
        }
        if (!text.empty()) {
            text += ", ";
        }
        text += fmt::format("{} {:#018x}", StageName(slot), hashes[slot]);
    }
    return text;
}

std::string ShortStages(const std::array<u64, GfxDebug::StageSlots>& hashes) {
    std::string text;
    for (u32 slot = 0; slot < GfxDebug::StageSlots; ++slot) {
        if (hashes[slot] != 0) {
            text += fmt::format("{}{} ..{:08x}", text.empty() ? "" : "  ", StageName(slot),
                                hashes[slot] & 0xffffffffu);
        }
    }
    return text.empty() ? "-" : text;
}

std::string Quote(const std::string& text) {
    std::string quoted = "> ";
    for (const char c : text) {
        quoted += c;
        if (c == '\n') {
            quoted += "> ";
        }
    }
    return quoted;
}

std::string ExpandTabs(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        if (c == '\t') {
            out += "    ";
        } else {
            out += c;
        }
    }
    return out;
}

std::string SnippetText(const SourceFile& source, const CodeSpan& span, int context) {
    std::string text;
    const int total = static_cast<int>(source.lines.size());
    const int from = std::max(1, span.first - context);
    const int to = std::min(total, span.last + context);
    for (int n = from; n <= to; ++n) {
        const bool hot = n >= span.first && n <= span.last;
        text += fmt::format("{}{:>5} | {}\n", hot ? ">" : " ", n, source.lines[n - 1]);
    }
    return text;
}

void ReplaceAll(std::string& text, std::string_view from, const std::string& to) {
    for (size_t pos = text.find(from); pos != std::string::npos;
         pos = text.find(from, pos + to.size())) {
        text.replace(pos, from.size(), to);
    }
}

std::string LaunchEditor(const std::string& path, int line, const std::string& display) {
    if (Options.source_editor_cli.empty()) {
        SetClipboardText(display.c_str());
        return "No source editor command is set (GPU Tools > Options). Location copied instead.";
    }
    std::string cli = Options.source_editor_cli;
    ReplaceAll(cli, "{file}", path);
    ReplaceAll(cli, "{line}", std::to_string(line));
    cli += " 2>&1";
    std::thread([cli = std::move(cli)] {
        std::string output;
        int status = -1;
        if (FILE* pipe = popen(cli.c_str(), "r")) {
            std::array<char, 256> buffer;
            while (fgets(buffer.data(), buffer.size(), pipe)) {
                output += buffer.data();
            }
            status = pclose(pipe);
        }
        if (status != 0) {
            std::scoped_lock lock{editor_error_mutex};
            editor_error = "Source editor command failed: " + std::string{FirstLine(output)};
        }
    }).detach();
    return fmt::format("Opening {} in the editor...", display);
}

std::string TakePendingEditorError() {
    std::string message;
    std::scoped_lock lock{editor_error_mutex};
    message.swap(editor_error);
    return message;
}

std::string LogCoverageWarning() {
    using Class = Common::Log::Class;
    static constexpr std::array classes{Class::Render, Class::Render_Vulkan,
                                        Class::Render_Recompiler, Class::Lib_GnmDriver,
                                        Class::Lib_VideoOut};
    std::string names;
    for (const Class log_class : classes) {
        if (Common::Log::g_class_levels[static_cast<size_t>(log_class)] >
            Common::Log::Level::Warning) {
            if (!names.empty()) {
                names += ", ";
            }
            names += Common::Log::NameOf(log_class);
        }
    }
    return names;
}

void CopyButton(const char* id, const std::string& text) {
    PushID(id);
    if (SmallButton("Copy")) {
        SetClipboardText(text.c_str());
    }
    PopID();
}

} // Anonymous namespace

void GfxIssueViewer::Update() {
    GfxDebug::SetCaptureLogs(capture_logs);
    if (!pause_on_new_error) {
        armed = false;
        return;
    }
    const Summary summary = GfxDebug::GetSummary();
    if (!armed) {
        armed = true;
        seen_error_serial = summary.error_serial;
        return;
    }
    if (summary.error_serial == seen_error_serial) {
        return;
    }
    seen_error_serial = summary.error_serial;

    Refresh(true);
    const Issue* newest = nullptr;
    for (const Issue& issue : issues) {
        if (issue.severity == Severity::Error && !issue.muted &&
            (!newest || issue.first_frame >= newest->first_frame)) {
            newest = &issue;
        }
    }
    if (newest) {
        Select(newest->id);
        SetStatus(fmt::format("Emulation paused: new graphics error at {}", Location(*newest)));
    }
    open = true;
    if (!DebugState.IsGuestThreadsPaused()) {
        DebugState.PauseGuestThreads();
    }
}

void GfxIssueViewer::Select(u64 issue_id) {
    selected_id = issue_id;
    selected_draw = 0;
}

void GfxIssueViewer::SetStatus(std::string text) {
    status = std::move(text);
    status_until = GetTime() + 8.0;
}

void GfxIssueViewer::OpenInEditor(const std::string& file, int line) {
    const SourceFile& source = source_cache.Get(file, Options.source_root, GetTime());
    const std::string path = source.found ? source.resolved_path : file;
    SetStatus(LaunchEditor(path, line, fmt::format("{}:{}", RelativeSourcePath(file), line)));
}

void GfxIssueViewer::Refresh(bool force) {
    const double now = GetTime();
    if (!force && now - last_refresh < 0.1) {
        return;
    }
    last_refresh = now;
    issues = GfxDebug::Snapshot();
    draws = GfxDebug::SnapshotDraws();
    issue_index.clear();
    for (size_t i = 0; i < issues.size(); ++i) {
        issue_index.emplace(issues[i].id, i);
    }
}

const Issue* GfxIssueViewer::FindIssue(u64 id) const {
    const auto it = issue_index.find(id);
    return it == issue_index.end() ? nullptr : &issues[it->second];
}

std::string GfxIssueViewer::Markdown(const Issue& issue, int context_lines) {
    std::string out = fmt::format("**{}** `{}` in `{}`\n", SeverityLabel(issue.severity),
                                  Location(issue), FunctionName(issue.func));
    out += Quote(issue.message.empty() ? "(no message recorded)" : issue.message);
    out += fmt::format("\n\n- Category: {}\n", CategoryLabel(issue.category));
    if (issue.affected_draws != 0) {
        out += fmt::format("- Draws affected: {}\n", issue.affected_draws);
    }
    out +=
        fmt::format("- Seen {} time(s) in {} frame(s), frames {} to {}, thread `{}`\n", issue.count,
                    issue.frames_seen, issue.first_frame, issue.last_frame, issue.thread);
    if (HasStageHashes(issue.stage_hashes)) {
        out += fmt::format("- Shaders: {} (draw #{} of the frame)\n",
                           StageSummary(issue.stage_hashes), issue.draw_index);
    }
    if (issue.scope_count != 0) {
        out += "- Reached via:\n";
        for (u32 i = 0; i < issue.scope_count; ++i) {
            const auto& scope = issue.scopes[i];
            out += fmt::format("  - `{}:{}` in `{}`\n", RelativeSourcePath(scope.file), scope.line,
                               FunctionName(scope.func));
        }
    }
    const SourceFile& source = source_cache.Get(issue.file, Options.source_root, GetTime());
    if (source.found) {
        const CodeSpan span = LocateCode(source, issue.line, issue.signature);
        out += fmt::format("\n```cpp\n// {}\n{}```\n", RelativeSourcePath(issue.file),
                           SnippetText(source, span, context_lines));
    }
    return out;
}

std::string GfxIssueViewer::Report(const Summary& summary) {
    std::string report =
        fmt::format("### shadPS4 graphics issue report\n"
                    "Build: {} ({} @ {})\n"
                    "Frame: {} | errors: {} | warnings: {} | notices: {} | "
                    "flagged draws last frame: {} of {}\n\n",
                    Common::g_version, Common::g_scm_branch, Common::g_scm_rev, summary.frame,
                    summary.errors, summary.warnings, summary.notices,
                    summary.flagged_draws_last_frame, summary.draws_last_frame);
    if (visible.empty()) {
        report += "No issues recorded.\n";
    }
    for (const size_t index : visible) {
        report += Markdown(issues[index], 3);
        report += "\n";
    }
    return report;
}

void GfxIssueViewer::DrawBadge() {
    const Summary summary = GfxDebug::GetSummary();

    ImVec4 color = HealthyColor;
    std::string label = "GFX OK";
    if (summary.live_errors != 0) {
        color = ErrorColor;
        label =
            fmt::format("GFX {} error{}", summary.live_errors, summary.live_errors == 1 ? "" : "s");
        if (summary.live_warnings != 0) {
            label += fmt::format(", {} warn", summary.live_warnings);
        }
    } else if (summary.live_warnings != 0) {
        color = WarningColor;
        label = fmt::format("GFX {} warning{}", summary.live_warnings,
                            summary.live_warnings == 1 ? "" : "s");
    } else if (const u32 past = summary.errors + summary.warnings; past != 0) {
        label = fmt::format("GFX OK ({} earlier)", past);
    }
    if (summary.flagged_draws_last_frame != 0) {
        label += fmt::format(" | {}/{} draws flagged", summary.flagged_draws_last_frame,
                             summary.draws_last_frame);
        if (summary.live_errors == 0) {
            color = WarningColor;
        }
    }
    if (summary.dropped_draws_last_frame != 0) {
        label += fmt::format(" ({} dropped)", summary.dropped_draws_last_frame);
        if (summary.live_errors == 0) {
            color = WarningColor;
        }
    }
    if (summary.paused) {
        label += " [capture paused]";
        color = NoticeColor;
    }

    const ImGuiIO& io = GetIO();
    if (badge_pinned) {
        float top = 0.0f;
        if (const ImGuiWindow* fps = FindWindowByName("Video Info"); fps && fps->WasActive) {
            top = fps->Pos.y + fps->Size.y;
        }
        SetNextWindowPos({io.DisplaySize.x, top}, ImGuiCond_Always, {1.0f, 0.0f});
    }

    if (Begin("Graphics Health", nullptr,
              ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDecoration |
                  ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDocking |
                  ImGuiWindowFlags_NoSavedSettings)) {
        if (GetCurrentContext()->MovingWindow == GetCurrentWindowRead() &&
            IsMouseDragging(ImGuiMouseButton_Left)) {
            badge_pinned = false;
        }

        const float height = GetTextLineHeight();
        const ImVec2 origin = GetCursorScreenPos();
        GetWindowDrawList()->AddCircleFilled({origin.x + height * 0.5f, origin.y + height * 0.5f},
                                             height * 0.32f, ColorConvertFloat4ToU32(color));
        Dummy({height, height});
        SameLine();
        TextColored(color, "%s", label.c_str());

        if (IsWindowHovered()) {
            const ImVec2 drag = GetMouseDragDelta(ImGuiMouseButton_Left, 0.0f);
            if (IsMouseReleased(ImGuiMouseButton_Left) &&
                drag.x * drag.x + drag.y * drag.y < 16.0f) {
                open = !open;
            }
            BeginTooltip();
            PushTextWrapPos(GetFontSize() * 48.0f);
            const auto current = GfxDebug::Snapshot();
            std::vector<const Issue*> live;
            for (const Issue& issue : current) {
                if (!issue.muted && issue.severity != Severity::Notice &&
                    FramesAgo(summary.frame, issue.last_frame) <= GfxDebug::LiveWindowFrames) {
                    live.push_back(&issue);
                }
            }
            std::ranges::sort(live, [](const Issue* a, const Issue* b) {
                return a->severity != b->severity ? a->severity > b->severity
                                                  : a->last_frame > b->last_frame;
            });
            if (live.empty()) {
                TextUnformatted("No graphics problems in the last 2 seconds of frames.");
            }
            for (size_t i = 0; i < std::min<size_t>(live.size(), 4); ++i) {
                TextColored(SeverityColor(live[i]->severity), "%s",
                            SeverityLabel(live[i]->severity));
                SameLine();
                Text("%s", Location(*live[i]).c_str());
                Indent();
                TextWrapped("%s", std::string{FirstLine(live[i]->message)}.c_str());
                Unindent();
            }
            if (live.size() > 4) {
                TextDisabled("... and %zu more", live.size() - 4);
            }
            Separator();
            TextDisabled("Click to open the issue list, right-click for options");
            PopTextWrapPos();
            EndTooltip();
        }

        if (BeginPopupContextWindow()) {
            if (MenuItem("Open issue list", nullptr, open)) {
                open = !open;
            }
            bool capture_paused = summary.paused;
            if (MenuItem("Pause capture", nullptr, capture_paused)) {
                GfxDebug::SetPaused(!capture_paused);
            }
            if (MenuItem("Clear issues")) {
                GfxDebug::Clear();
                selected_id = 0;
                selected_draw = 0;
                Refresh(true);
            }
            if (MenuItem("Hide badge", "Ctrl+F1")) {
                show_badge = false;
            }
            EndPopup();
        }
    }
    End();
}

void GfxIssueViewer::Draw() {
    SetNextWindowSize({1040.0f, 720.0f}, ImGuiCond_FirstUseEver);
    if (!Begin("Graphics Issues", &open)) {
        End();
        return;
    }
    if (std::string error = TakePendingEditorError(); !error.empty()) {
        SetStatus(std::move(error));
    }
    Refresh();

    const Summary summary = GfxDebug::GetSummary();
    RebuildVisible(summary.frame);
    DrawToolbar(summary);

    if (BeginTabBar("##gfx_tabs")) {
        if (BeginTabItem("Issues")) {
            DrawIssueTable(summary);
            EndTabItem();
        }
        const std::string draws_label =
            fmt::format("Flagged draws ({})###gfx_draws_tab", draws.size());
        if (BeginTabItem(draws_label.c_str())) {
            DrawDrawsTable(summary);
            EndTabItem();
        }
        EndTabBar();
    }

    if (BeginChild("##gfx_details", {0.0f, 0.0f})) {
        DrawDetails();
    }
    EndChild();
    End();
}

void GfxIssueViewer::RebuildVisible(u32 frame) {
    visible.clear();
    const std::string_view needle{search};
    for (size_t i = 0; i < issues.size(); ++i) {
        const Issue& issue = issues[i];
        if (issue.muted && !show_muted) {
            continue;
        }
        if ((issue.severity == Severity::Error && !show_errors) ||
            (issue.severity == Severity::Warning && !show_warnings) ||
            (issue.severity == Severity::Notice && !show_notices)) {
            continue;
        }
        if (live_only && FramesAgo(frame, issue.last_frame) > GfxDebug::LiveWindowFrames) {
            continue;
        }
        if (!needle.empty() && !MatchesSearch(issue, needle)) {
            continue;
        }
        visible.push_back(i);
    }
}

void GfxIssueViewer::DrawToolbar(const Summary& summary) {
    if (Button("Clear")) {
        GfxDebug::Clear();
        selected_id = 0;
        selected_draw = 0;
        Refresh(true);
    }
    SameLine();
    bool capture_paused = summary.paused;
    if (Checkbox("Pause capture", &capture_paused)) {
        GfxDebug::SetPaused(capture_paused);
    }
    SameLine();
    Checkbox("Pause emulation on new error", &pause_on_new_error);
    if (IsItemHovered()) {
        SetTooltip("Freezes the game the moment a new error is recorded,\n"
                   "so the broken frame stays on screen while you inspect it.");
    }
    SameLine();
    Checkbox("Include existing log messages", &capture_logs);
    if (IsItemHovered()) {
        SetTooltip("Off by default: the list only shows problems found by the detectors in the\n"
                   "renderer code. Turn this on to also relay LOG_WARNING/LOG_ERROR output from\n"
                   "the renderer and the Vulkan validation layer.");
    }
    SameLine();
    if (Button("Copy report")) {
        SetClipboardText(Report(summary).c_str());
    }
    if (IsItemHovered()) {
        SetTooltip("Copies every listed issue as Markdown with file:line and the code,\n"
                   "ready to paste into a GitHub issue or PR.");
    }

    PushStyleColor(ImGuiCol_Text, ErrorColor);
    Checkbox(fmt::format("Errors {}###gfx_errors", summary.errors).c_str(), &show_errors);
    PopStyleColor();
    SameLine();
    PushStyleColor(ImGuiCol_Text, WarningColor);
    Checkbox(fmt::format("Warnings {}###gfx_warnings", summary.warnings).c_str(), &show_warnings);
    PopStyleColor();
    SameLine();
    PushStyleColor(ImGuiCol_Text, NoticeColor);
    Checkbox(fmt::format("Notices {}###gfx_notices", summary.notices).c_str(), &show_notices);
    PopStyleColor();
    if (IsItemHovered()) {
        SetTooltip("Suspicious but often harmless findings, for example an unused null texture\n"
                   "slot. They never flag a draw. Hidden by default.");
    }
    SameLine();
    Checkbox("Live only", &live_only);
    if (IsItemHovered()) {
        SetTooltip("Only show issues seen during the last %u frames.", GfxDebug::LiveWindowFrames);
    }
    if (summary.muted != 0) {
        SameLine();
        Checkbox(fmt::format("Show muted {}###gfx_muted", summary.muted).c_str(), &show_muted);
    }
    SetNextItemWidth(-FLT_MIN);
    InputTextWithHint("##gfx_search", "Search file, function or message", search, sizeof(search));

    if (GetTime() < status_until) {
        TextColored(HealthyColor, "%s", status.c_str());
    }
    TextDisabled("Frame %u | last frame: %u of %u draws flagged, %u dropped | %zu of %zu issues "
                 "shown",
                 summary.frame, summary.flagged_draws_last_frame, summary.draws_last_frame,
                 summary.dropped_draws_last_frame, visible.size(), issues.size());
    if (summary.overflow != 0) {
        TextColored(WarningColor,
                    "%u further distinct issues were dropped (limit reached). Press Clear.",
                    summary.overflow);
    }
    if (capture_logs) {
        if (const std::string classes = LogCoverageWarning(); !classes.empty()) {
            TextColored(WarningColor,
                        "Log level for %s is above Warning, so log messages from there are not "
                        "captured.",
                        classes.c_str());
        }
    }
}

void GfxIssueViewer::DrawIssueTable(const Summary& summary) {
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_Sortable |
                                      ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                      ImGuiTableFlags_BordersInnerV;
    const float height = std::max(GetContentRegionAvail().y * 0.32f, 110.0f);
    if (!BeginTable("##gfx_issue_table", 7, flags, {0.0f, height})) {
        return;
    }
    TableSetupScrollFreeze(0, 1);
    TableSetupColumn("Sev",
                     ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_DefaultSort |
                         ImGuiTableColumnFlags_PreferSortDescending,
                     56.0f);
    TableSetupColumn("Draws",
                     ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending,
                     56.0f);
    TableSetupColumn("Hits",
                     ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending,
                     52.0f);
    TableSetupColumn("Last", ImGuiTableColumnFlags_WidthFixed, 76.0f);
    TableSetupColumn("Category", ImGuiTableColumnFlags_WidthFixed, 132.0f);
    TableSetupColumn("Where (file:line)", ImGuiTableColumnFlags_WidthFixed, 250.0f);
    TableSetupColumn("What", ImGuiTableColumnFlags_WidthStretch);
    TableHeadersRow();

    if (const ImGuiTableSortSpecs* specs = TableGetSortSpecs()) {
        std::ranges::stable_sort(visible, [&](size_t lhs, size_t rhs) {
            const Issue& a = issues[lhs];
            const Issue& b = issues[rhs];
            for (int n = 0; n < specs->SpecsCount; ++n) {
                const ImGuiTableColumnSortSpecs& spec = specs->Specs[n];
                int cmp = 0;
                switch (spec.ColumnIndex) {
                case 0:
                    cmp = static_cast<int>(a.severity) - static_cast<int>(b.severity);
                    break;
                case 1:
                    cmp = a.affected_draws < b.affected_draws
                              ? -1
                              : (a.affected_draws > b.affected_draws ? 1 : 0);
                    break;
                case 2:
                    cmp = a.count < b.count ? -1 : (a.count > b.count ? 1 : 0);
                    break;
                case 3:
                    cmp = b.last_frame < a.last_frame ? -1 : (b.last_frame > a.last_frame ? 1 : 0);
                    break;
                case 4:
                    cmp = static_cast<int>(a.category) - static_cast<int>(b.category);
                    break;
                case 5:
                    cmp = a.file.compare(b.file);
                    if (cmp == 0) {
                        cmp = a.line - b.line;
                    }
                    break;
                default:
                    cmp = a.message.compare(b.message);
                    break;
                }
                if (cmp != 0) {
                    return spec.SortDirection == ImGuiSortDirection_Ascending ? cmp < 0 : cmp > 0;
                }
            }
            return a.last_frame != b.last_frame ? a.last_frame > b.last_frame : a.id < b.id;
        });
    }

    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(visible.size()));
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const Issue& issue = issues[visible[row]];
            const u32 frames_ago = FramesAgo(summary.frame, issue.last_frame);
            const bool live = frames_ago <= GfxDebug::LiveWindowFrames;

            TableNextRow();
            TableNextColumn();
            PushID(reinterpret_cast<const void*>(static_cast<uintptr_t>(issue.id)));
            PushStyleColor(ImGuiCol_Text, SeverityColor(issue.severity));
            if (Selectable(SeverityLabel(issue.severity), issue.id == selected_id,
                           ImGuiSelectableFlags_SpanAllColumns)) {
                selected_id = issue.id;
                selected_draw = 0;
            }
            PopStyleColor();
            if (IsItemHovered() && IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                OpenInEditor(issue.file, issue.line);
            }
            DrawRowMenu(issue);

            TableNextColumn();
            if (issue.affected_draws != 0) {
                TextUnformatted(FormatCount(issue.affected_draws).c_str());
            } else {
                TextDisabled("-");
            }
            TableNextColumn();
            TextUnformatted(FormatCount(issue.count).c_str());
            TableNextColumn();
            if (frames_ago <= 1) {
                TextUnformatted("now");
            } else if (live) {
                Text("%u f ago", frames_ago);
            } else {
                TextDisabled("%u f ago", frames_ago);
            }
            TableNextColumn();
            if (issue.source == Source::Log) {
                Text("%s (log)", CategoryLabel(issue.category));
            } else {
                TextUnformatted(CategoryLabel(issue.category));
            }
            TableNextColumn();
            TextUnformatted(ShortLocation(issue).c_str());
            if (IsItemHovered()) {
                SetTooltip("%s:%d\nin %s", RelativeSourcePath(issue.file).c_str(), issue.line,
                           FunctionName(issue.func).c_str());
            }
            TableNextColumn();
            const std::string_view first_line = FirstLine(issue.message);
            TextUnformatted(first_line.data(), first_line.data() + first_line.size());
            PopID();
        }
    }
    EndTable();
}

void GfxIssueViewer::DrawDrawsTable(const Summary& summary) {
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV;
    const float height = std::max(GetContentRegionAvail().y * 0.32f, 110.0f);
    if (draws.empty()) {
        TextDisabled("No draw has been flagged. Draws that run with an approximated or ignored "
                     "state, or that get dropped, are listed here.");
        Dummy({0.0f, height - GetTextLineHeightWithSpacing()});
        return;
    }
    if (!BeginTable("##gfx_draw_table", 6, flags, {0.0f, height})) {
        return;
    }
    TableSetupScrollFreeze(0, 1);
    TableSetupColumn("Frame", ImGuiTableColumnFlags_WidthFixed, 62.0f);
    TableSetupColumn("Draw", ImGuiTableColumnFlags_WidthFixed, 72.0f);
    TableSetupColumn("Shaders", ImGuiTableColumnFlags_WidthFixed, 250.0f);
    TableSetupColumn("Problems", ImGuiTableColumnFlags_WidthFixed, 66.0f);
    TableSetupColumn("First problem (file:line)", ImGuiTableColumnFlags_WidthFixed, 250.0f);
    TableSetupColumn("What", ImGuiTableColumnFlags_WidthStretch);
    TableHeadersRow();

    const int count = static_cast<int>(draws.size());
    ImGuiListClipper clipper;
    clipper.Begin(count);
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const FlaggedDraw& draw = draws[count - 1 - row];
            const Issue* first = draw.issue_count != 0 ? FindIssue(draw.issue_ids[0]) : nullptr;

            TableNextRow();
            TableNextColumn();
            PushID(reinterpret_cast<const void*>(static_cast<uintptr_t>(draw.serial)));
            const bool live = FramesAgo(summary.frame, draw.frame) <= GfxDebug::LiveWindowFrames;
            if (!live) {
                PushStyleColor(ImGuiCol_Text, GetStyleColorVec4(ImGuiCol_TextDisabled));
            }
            if (Selectable(fmt::format("{}", draw.frame).c_str(), draw.serial == selected_draw,
                           ImGuiSelectableFlags_SpanAllColumns)) {
                selected_draw = draw.serial;
                if (first) {
                    selected_id = first->id;
                }
            }
            TableNextColumn();
            Text("%s #%u", draw.compute ? "Disp" : "Draw", draw.draw_index);
            TableNextColumn();
            TextUnformatted(ShortStages(draw.stage_hashes).c_str());
            TableNextColumn();
            Text("%u", draw.total_issues);
            TableNextColumn();
            if (first) {
                PushStyleColor(ImGuiCol_Text, SeverityColor(first->severity));
                TextUnformatted(ShortLocation(*first).c_str());
                PopStyleColor();
            } else {
                TextDisabled("(cleared)");
            }
            TableNextColumn();
            if (first) {
                const std::string_view first_line = FirstLine(first->message);
                TextUnformatted(first_line.data(), first_line.data() + first_line.size());
            }
            if (!live) {
                PopStyleColor();
            }
            PopID();
        }
    }
    EndTable();
}

void GfxIssueViewer::DrawRowMenu(const Issue& issue) {
    if (!BeginPopupContextItem("##gfx_row_menu")) {
        return;
    }
    selected_id = issue.id;
    selected_draw = 0;
    if (MenuItem("Open in editor")) {
        OpenInEditor(issue.file, issue.line);
    }
    if (MenuItem("Copy source location")) {
        SetClipboardText(Location(issue).c_str());
    }
    if (MenuItem("Copy as Markdown")) {
        SetClipboardText(Markdown(issue, 4).c_str());
    }
    Separator();
    if (MenuItem(issue.muted ? "Unmute this issue" : "Mute this issue")) {
        GfxDebug::SetMuted(issue.id, !issue.muted);
        Refresh(true);
    }
    EndPopup();
}

void GfxIssueViewer::DrawCode(const Issue& issue) {
    if (code_issue_id != issue.id) {
        code_issue_id = issue.id;
        code_scope = 0;
    }
    code_scope = std::min(code_scope, issue.scope_count);

    std::string file = issue.file;
    std::string signature = issue.signature;
    std::string func = issue.func;
    int line = issue.line;
    if (code_scope != 0) {
        const auto& scope = issue.scopes[code_scope - 1];
        file = scope.file;
        line = scope.line;
        func = scope.func;
        signature = scope.signature ? scope.signature : "";
    }

    if (code_scope == 0) {
        TextDisabled(issue.source == Source::Detector ? "Detector in %s" : "Log call in %s",
                     FunctionName(func).c_str());
    } else {
        TextDisabled("Caller %s", FunctionName(func).c_str());
        SameLine();
        if (SmallButton("Back to the issue")) {
            code_scope = 0;
        }
    }
    SameLine();
    if (SmallButton(code_context > 6 ? "Less context" : "More context")) {
        code_context = code_context > 6 ? 6 : 18;
    }

    const SourceFile& source = source_cache.Get(file, Options.source_root, GetTime());
    if (!source.found) {
        TextColored(WarningColor, "Source file not found on this machine:");
        TextDisabled("%s", file.c_str());
        PushTextWrapPos(0.0f);
        TextUnformatted("Set 'Source root' in GPU Tools > Options to the folder that contains "
                        "'src', or run the emulator on the machine that built it.");
        PopTextWrapPos();
        return;
    }
    const CodeSpan span = LocateCode(source, line, signature);
    SameLine();
    if (SmallButton("Open this line in editor")) {
        OpenInEditor(file, span.first);
    }
    if (span.checked && !span.matched) {
        TextColored(WarningColor,
                    "The detector's text is not in this file any more: the source on disk differs "
                    "from the running build, so the lines below may not match.");
    } else if (span.drift > 0) {
        TextColored(WarningColor,
                    "The source changed since this build: this code is now %d lines away from "
                    "where the binary says.",
                    span.drift);
    }

    const int total = static_cast<int>(source.lines.size());
    const int from = std::max(1, span.first - code_context);
    int to = std::min(total, span.last + std::max(code_context - 2, 3));
    to = std::min(to, from + 59);

    const float line_height = GetTextLineHeightWithSpacing();
    const int rows = to - from + 1;
    const float child_height = std::min<float>(rows, 21) * line_height + GetStyle().ScrollbarSize +
                               GetStyle().WindowPadding.y * 2.0f;
    float text_width = 0.0f;
    for (int n = from; n <= to; ++n) {
        text_width = std::max(text_width, CalcTextSize(ExpandTabs(source.lines[n - 1]).c_str()).x);
    }
    const float gutter = CalcTextSize("00000 > ").x;

    PushStyleColor(ImGuiCol_ChildBg, ImVec4{0.07f, 0.07f, 0.08f, 1.0f});
    if (BeginChild("##gfx_code", {0.0f, child_height}, 0, ImGuiWindowFlags_HorizontalScrollbar)) {
        ImDrawList* draw_list = GetWindowDrawList();
        ImVec4 hot_color = SeverityColor(issue.severity);
        hot_color.w = 0.30f;
        const ImU32 hot_fill = ColorConvertFloat4ToU32(hot_color);
        const float row_width = std::max(GetContentRegionAvail().x, gutter + text_width + 8.0f);
        for (int n = from; n <= to; ++n) {
            const bool hot = n >= span.first && n <= span.last;
            const ImVec2 origin = GetCursorScreenPos();
            if (hot) {
                draw_list->AddRectFilled(origin, {origin.x + row_width, origin.y + line_height},
                                         hot_fill);
            }
            TextDisabled("%5d", n);
            SameLine(0.0f, 0.0f);
            TextUnformatted(hot ? " > " : "   ");
            SameLine(0.0f, 0.0f);

            const std::string text = ExpandTabs(source.lines[n - 1]);
            const size_t comment = FindLineComment(text);
            if (comment == std::string::npos) {
                TextUnformatted(text.c_str(), text.c_str() + text.size());
            } else {
                if (comment != 0) {
                    TextUnformatted(text.c_str(), text.c_str() + comment);
                    SameLine(0.0f, 0.0f);
                }
                TextColored(CommentColor, "%s", text.c_str() + comment);
            }
        }
    }
    EndChild();
    PopStyleColor();
}

void GfxIssueViewer::DrawDetails() {
    const Issue* issue = FindIssue(selected_id);
    if (!issue) {
        Spacing();
        TextDisabled("Select an issue above to see the code behind it.");
        return;
    }
    PushID(reinterpret_cast<const void*>(static_cast<uintptr_t>(issue->id)));

    SeparatorText("Where");
    PushStyleColor(ImGuiCol_Text, SeverityColor(issue->severity));
    TextUnformatted(Location(*issue).c_str());
    PopStyleColor();
    SameLine();
    CopyButton("copy_location", Location(*issue));
    SameLine();
    if (SmallButton("Open in editor")) {
        OpenInEditor(issue->file, issue->line);
    }
    SameLine();
    if (SmallButton(issue->muted ? "Unmute" : "Mute")) {
        GfxDebug::SetMuted(issue->id, !issue->muted);
        Refresh(true);
    }
    if (issue->func == "lambda" || issue->func == "operator()") {
        TextUnformatted("in a lambda (see 'Reached via' for the enclosing function)");
    } else {
        Text("in %s", FunctionName(issue->func).c_str());
    }
    TextDisabled("%s", issue->file.c_str());

    SeparatorText("Code");
    DrawCode(*issue);

    SeparatorText("What is wrong");
    PushTextWrapPos(0.0f);
    TextUnformatted(issue->message.empty() ? "(no message recorded)" : issue->message.c_str());
    PopTextWrapPos();
    if (issue->recent_messages.size() > 1 &&
        TreeNode("others", "Other messages seen at this line (%zu)",
                 issue->recent_messages.size() - 1)) {
        for (const std::string& other : issue->recent_messages) {
            if (other != issue->message) {
                BulletText("%s", other.c_str());
            }
        }
        TreePop();
    }

    if (issue->scope_count != 0) {
        SeparatorText("Reached via (innermost first)");
        for (u32 i = 0; i < issue->scope_count; ++i) {
            const auto& scope = issue->scopes[i];
            PushID(static_cast<int>(i));
            if (SmallButton("View code")) {
                code_scope = i + 1;
            }
            PopID();
            SameLine();
            Text("%s:%d  %s", RelativeSourcePath(scope.file).c_str(), scope.line,
                 FunctionName(scope.func).c_str());
        }
    }

    SeparatorText("When");
    if (issue->affected_draws != 0) {
        Text("Affected %llu draw(s). Detected %llu time(s) across %u frame(s), first at frame %u, "
             "last at frame %u",
             static_cast<unsigned long long>(issue->affected_draws),
             static_cast<unsigned long long>(issue->count), issue->frames_seen, issue->first_frame,
             issue->last_frame);
    } else {
        Text("Detected %llu time(s) across %u frame(s), first at frame %u, last at frame %u",
             static_cast<unsigned long long>(issue->count), issue->frames_seen, issue->first_frame,
             issue->last_frame);
    }
    Text("Thread: %s", issue->thread.c_str());

    if (HasStageHashes(issue->stage_hashes)) {
        SeparatorText("Shaders bound at the time");
        TextDisabled(
            "Draw #%u of the frame. Search these names in GPU Tools > Show loaded shaders.",
            issue->draw_index);
        for (u32 slot = 0; slot < GfxDebug::StageSlots; ++slot) {
            if (issue->stage_hashes[slot] == 0) {
                continue;
            }
            const std::string hash = fmt::format("{:#018x}", issue->stage_hashes[slot]);
            Text("%s  %s", StageName(slot), hash.c_str());
            SameLine();
            PushID(static_cast<int>(slot));
            CopyButton("copy_hash", hash);
            PopID();
        }
    }

    const auto draw = std::ranges::find(draws, selected_draw, &FlaggedDraw::serial);
    const bool in_draw =
        draw != draws.end() &&
        std::find(draw->issue_ids.begin(), draw->issue_ids.begin() + draw->issue_count,
                  issue->id) != draw->issue_ids.begin() + draw->issue_count;
    if (in_draw && draw->total_issues > 1) {
        SeparatorText("Other problems in this draw");
        for (u32 i = 0; i < draw->issue_count; ++i) {
            const Issue* other = FindIssue(draw->issue_ids[i]);
            if (!other || other->id == issue->id) {
                continue;
            }
            PushID(static_cast<int>(i));
            PushStyleColor(ImGuiCol_Text, SeverityColor(other->severity));
            if (Selectable(fmt::format("{}  {}", ShortLocation(*other), FirstLine(other->message))
                               .c_str())) {
                selected_id = other->id;
            }
            PopStyleColor();
            PopID();
        }
        if (draw->total_issues > draw->issue_count) {
            TextDisabled("... and %u more", draw->total_issues - draw->issue_count);
        }
    }

    SeparatorText("What this usually means");
    PushTextWrapPos(0.0f);
    TextUnformatted(CategoryHint(issue->category));
    PopTextWrapPos();

    SeparatorText("Share");
    if (Button("Copy as Markdown")) {
        SetClipboardText(Markdown(*issue, 4).c_str());
    }
    PopID();
}

} // namespace Core::Devtools::Widget
