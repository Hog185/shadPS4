//  SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
//  SPDX-License-Identifier: GPL-2.0-or-later

#include "options.h"

#include <memory>
#include <string_view>
#include <imgui.h>

#include "video_core/renderer_vulkan/vk_presenter.h"

extern std::unique_ptr<Vulkan::Presenter> presenter;

namespace Core::Devtools {

TOptions Options;

void LoadOptionsConfig(const char* line) {
    char str[512];
    int i;
    float f;
    if (sscanf(line, "disassembler_cli_isa=%511[^\n]", str) == 1) {
        Options.disassembler_cli_isa = str;
        return;
    }
    if (sscanf(line, "disassembler_cli_spv=%511[^\n]", str) == 1) {
        Options.disassembler_cli_spv = str;
        return;
    }
    if (const std::string_view entry{line}; entry.starts_with("source_editor_cli=")) {
        Options.source_editor_cli = entry.substr(entry.find('=') + 1);
        return;
    }
    if (const std::string_view entry{line}; entry.starts_with("source_root=")) {
        Options.source_root = entry.substr(entry.find('=') + 1);
        return;
    }
    if (sscanf(line, "frame_dump_render_on_collapse=%d", &i) == 1) {
        Options.frame_dump_render_on_collapse = i != 0;
        return;
    }
}

void SerializeOptionsConfig(ImGuiTextBuffer* buf) {
    buf->appendf("disassembler_cli_isa=%s\n", Options.disassembler_cli_isa.c_str());
    buf->appendf("disassembler_cli_spv=%s\n", Options.disassembler_cli_spv.c_str());
    buf->appendf("source_editor_cli=%s\n", Options.source_editor_cli.c_str());
    buf->appendf("source_root=%s\n", Options.source_root.c_str());
    buf->appendf("frame_dump_render_on_collapse=%d\n", Options.frame_dump_render_on_collapse);
}

} // namespace Core::Devtools
