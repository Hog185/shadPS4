//  SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
//  SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "common/types.h"

namespace Core::Devtools::Widget {

struct SourceFile {
    bool found{};
    std::string resolved_path;
    std::vector<std::string> lines;
    std::string squashed;
    std::vector<u32> line_offsets;
    std::filesystem::file_time_type modified{};
    double checked_at{};
};

struct CodeSpan {
    int first{};
    int last{};
    int drift{};
    bool checked{};
    bool matched{};
};

class SourceCache {
public:
    const SourceFile& Get(const std::string& file, const std::string& source_root, double now);

private:
    std::unordered_map<std::string, SourceFile> files;
};

std::string RelativeSourcePath(std::string path);
CodeSpan LocateCode(const SourceFile& source, int reported_line, std::string_view signature);
size_t FindLineComment(std::string_view line);

} // namespace Core::Devtools::Widget
