//  SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
//  SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "source_view.h"
#include "video_core/gfx_issue_tracker.h"

namespace Core::Devtools::Widget {

class GfxIssueViewer {
public:
    bool open = false;
    bool show_badge = false;
    bool pause_on_new_error = false;
    bool live_only = false;
    bool show_notices = false;
    bool show_muted = false;
    bool capture_logs = false;

    void Update();
    void DrawBadge();
    void Draw();
    void Select(u64 issue_id);

private:
    void Refresh(bool force = false);
    void DrawToolbar(const GfxDebug::Summary& summary);
    void DrawIssueTable(const GfxDebug::Summary& summary);
    void DrawDrawsTable(const GfxDebug::Summary& summary);
    void DrawRowMenu(const GfxDebug::Issue& issue);
    void DrawDetails();
    void DrawCode(const GfxDebug::Issue& issue);
    void RebuildVisible(u32 frame);
    void SetStatus(std::string text);
    void OpenInEditor(const std::string& file, int line);
    std::string Markdown(const GfxDebug::Issue& issue, int context_lines);
    std::string Report(const GfxDebug::Summary& summary);
    const GfxDebug::Issue* FindIssue(u64 id) const;

    std::vector<GfxDebug::Issue> issues;
    std::vector<GfxDebug::FlaggedDraw> draws;
    std::unordered_map<u64, size_t> issue_index;
    std::vector<size_t> visible;
    SourceCache source_cache;
    std::string status;
    double status_until = 0.0;
    double last_refresh = -1.0;
    u64 selected_id = 0;
    u64 selected_draw = 0;
    u64 code_issue_id = 0;
    u32 code_scope = 0;
    int code_context = 6;
    u32 seen_error_serial = 0;
    bool armed = false;
    bool badge_pinned = true;
    bool show_errors = true;
    bool show_warnings = true;
    char search[128]{};
};

} // namespace Core::Devtools::Widget
