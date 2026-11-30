//  SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
//  SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>

#include "source_view.h"

namespace Core::Devtools::Widget {

namespace {

constexpr std::uintmax_t MaxSourceSize = 8u << 20;
constexpr size_t MaxCachedFiles = 24;
constexpr size_t MaxSignatureLength = 96;
constexpr int MaxStatementLines = 40;
constexpr double RecheckInterval = 2.0;

std::string Squash(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        if (!std::isspace(static_cast<unsigned char>(c))) {
            out += c;
        }
    }
    return out;
}

std::string ResolvePath(const std::string& file, const std::string& source_root) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(file, ec)) {
        return file;
    }
    if (source_root.empty()) {
        return {};
    }
    const std::filesystem::path root{source_root};
    const std::string relative = RelativeSourcePath(file);
    std::vector<std::filesystem::path> candidates{root / relative};
    if (relative.starts_with("src/")) {
        candidates.push_back(root / relative.substr(4));
    }
    for (const auto& candidate : candidates) {
        if (std::filesystem::is_regular_file(candidate, ec)) {
            return candidate.string();
        }
    }
    return {};
}

void Index(SourceFile& source, const std::string& content) {
    source.lines.clear();
    source.squashed.clear();
    source.line_offsets.clear();
    source.squashed.reserve(content.size());
    size_t begin = 0;
    while (begin <= content.size()) {
        size_t end = content.find('\n', begin);
        const bool last = end == std::string::npos;
        if (last) {
            end = content.size();
        }
        std::string line = content.substr(begin, end - begin);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        source.line_offsets.push_back(static_cast<u32>(source.squashed.size()));
        for (const char c : line) {
            if (!std::isspace(static_cast<unsigned char>(c))) {
                source.squashed += c;
            }
        }
        source.lines.push_back(std::move(line));
        if (last) {
            break;
        }
        begin = end + 1;
    }
    if (source.lines.size() > 1 && source.lines.back().empty()) {
        source.lines.pop_back();
        source.line_offsets.pop_back();
    }
    source.line_offsets.push_back(static_cast<u32>(source.squashed.size()));
}

int LineOfOffset(const SourceFile& source, size_t offset) {
    const auto it = std::upper_bound(source.line_offsets.begin(), source.line_offsets.end() - 1,
                                     static_cast<u32>(offset));
    return static_cast<int>(it - source.line_offsets.begin());
}

int StatementEnd(const std::vector<std::string>& lines, int start) {
    int depth = 0;
    bool opened = false;
    const int limit = std::min<int>(static_cast<int>(lines.size()), start + MaxStatementLines);
    for (int i = start; i <= limit; ++i) {
        const std::string& text = lines[i - 1];
        bool in_string = false;
        bool in_char = false;
        for (size_t c = 0; c < text.size(); ++c) {
            const char ch = text[c];
            if (in_string || in_char) {
                if (ch == '\\') {
                    ++c;
                } else if ((in_string && ch == '"') || (in_char && ch == '\'')) {
                    in_string = in_char = false;
                }
                continue;
            }
            if (ch == '"') {
                in_string = true;
            } else if (ch == '\'') {
                in_char = true;
            } else if (ch == '/' && c + 1 < text.size() && text[c + 1] == '/') {
                break;
            } else if (ch == '(') {
                ++depth;
                opened = true;
            } else if (ch == ')') {
                --depth;
            } else if (ch == ';' && opened && depth <= 0) {
                return i;
            }
        }
    }
    return start;
}

} // Anonymous namespace

std::string RelativeSourcePath(std::string path) {
    std::ranges::replace(path, '\\', '/');
    const auto pos = path.rfind("/src/");
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

size_t FindLineComment(std::string_view line) {
    bool in_string = false;
    bool in_char = false;
    for (size_t c = 0; c < line.size(); ++c) {
        const char ch = line[c];
        if (in_string || in_char) {
            if (ch == '\\') {
                ++c;
            } else if ((in_string && ch == '"') || (in_char && ch == '\'')) {
                in_string = in_char = false;
            }
            continue;
        }
        if (ch == '"') {
            in_string = true;
        } else if (ch == '\'') {
            in_char = true;
        } else if (ch == '/' && c + 1 < line.size() && line[c + 1] == '/') {
            return c;
        }
    }
    return std::string_view::npos;
}

const SourceFile& SourceCache::Get(const std::string& file, const std::string& source_root,
                                   double now) {
    if (files.size() > MaxCachedFiles && !files.contains(file)) {
        files.clear();
    }
    SourceFile& entry = files[file];
    if (entry.checked_at != 0.0 && now - entry.checked_at < RecheckInterval) {
        return entry;
    }
    entry.checked_at = now > 0.0 ? now : 1e-9;

    const std::string path = ResolvePath(file, source_root);
    std::error_code ec;
    if (path.empty() || std::filesystem::file_size(path, ec) > MaxSourceSize || ec) {
        entry.found = false;
        entry.resolved_path.clear();
        return entry;
    }
    const auto modified = std::filesystem::last_write_time(path, ec);
    if (entry.found && entry.resolved_path == path && !ec && modified == entry.modified) {
        return entry;
    }
    std::ifstream stream{path, std::ios::binary};
    if (!stream) {
        entry.found = false;
        return entry;
    }
    const std::string content{std::istreambuf_iterator<char>{stream},
                              std::istreambuf_iterator<char>{}};
    Index(entry, content);
    entry.found = true;
    entry.resolved_path = path;
    entry.modified = modified;
    return entry;
}

CodeSpan LocateCode(const SourceFile& source, int reported_line, std::string_view signature) {
    CodeSpan span;
    const int total = static_cast<int>(source.lines.size());
    if (total == 0) {
        return span;
    }
    const int line = std::clamp(reported_line, 1, total);
    span.first = span.last = line;
    if (signature.empty()) {
        return span;
    }

    span.checked = true;
    std::string needle = Squash(signature);
    needle.resize(std::min(needle.size(), MaxSignatureLength));
    int best_distance = -1;
    for (size_t pos = source.squashed.find(needle); pos != std::string::npos;
         pos = source.squashed.find(needle, pos + 1)) {
        const int start = LineOfOffset(source, pos);
        const int end = StatementEnd(source.lines, start);
        const int distance = line < start ? start - line : (line > end ? line - end : 0);
        if (best_distance < 0 || distance < best_distance) {
            best_distance = distance;
            span.first = start;
            span.last = end;
        }
    }
    span.matched = best_distance >= 0;
    span.drift = std::max(best_distance, 0);
    return span;
}

} // namespace Core::Devtools::Widget
