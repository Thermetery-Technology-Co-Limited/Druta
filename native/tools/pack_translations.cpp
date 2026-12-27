// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Checks the UI's UTF-8 translation tables and writes them as the C++ rows of
// ui/translations.cpp, in the byte order its binary search needs.
//
//   pack_translations OUTPUT TABLE...
//
// A table row is English<TAB>translation<TAB>translation<TAB>translation, with
// \n, \t, \\ and \s (space) escapes. Nothing is written when a row is refused.
#include <algorithm>
#include <array>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"

namespace {

using Catalog = std::map<std::string, std::array<std::string, 3>>;

// A JSON string is a valid C++ literal for these texts. Throws on invalid UTF-8.
std::string quote(const std::string& text) { return nlohmann::json(text).dump(); }

// Every printf conversion of a text, complete with flags, width, precision and
// length, and every %%. A stray % is one of its own, so it cannot appear or
// disappear unnoticed either.
std::vector<std::string> conversions(const std::string& text) {
    static const std::regex conversion(
        R"re(%(?:%|[-+#0 ']*(?:[0-9]+|\*)?(?:\.(?:[0-9]*|\*))?(?:hh|ll|[hljztL]|I32|I64)?[diouxXfFeEgGaAcCsSpn])|%)re");
    return {std::sregex_token_iterator(text.begin(), text.end(), conversion), {}};
}

bool blank(std::string_view text) {
    static constexpr std::string_view spaces[] = {
        " ", "\t", "\n", "\v", "\f", "\r", "\x1c", "\x1d", "\x1e", "\x1f", "\xc2\x85", "\xc2\xa0", "\xe1\x9a\x80",
        "\xe2\x80\x80", "\xe2\x80\x81", "\xe2\x80\x82", "\xe2\x80\x83", "\xe2\x80\x84", "\xe2\x80\x85", "\xe2\x80\x86",
        "\xe2\x80\x87", "\xe2\x80\x88", "\xe2\x80\x89", "\xe2\x80\x8a", "\xe2\x80\xa8", "\xe2\x80\xa9", "\xe2\x80\xaf",
        "\xe2\x81\x9f", "\xe3\x80\x80"};
    while (!text.empty()) {
        const auto space = std::find_if(std::begin(spaces), std::end(spaces),
                                        [&](std::string_view one) { return text.substr(0, one.size()) == one; });
        if (space == std::end(spaces)) return false;
        text.remove_prefix(space->size());
    }
    return true;
}

std::vector<std::string> split_row(std::string_view line) {
    std::vector<std::string> columns(1);
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char next = i + 1 < line.size() ? line[i + 1] : '\0';
        if (line[i] == '\t') {
            columns.emplace_back();
        } else if (line[i] == '\\' && (next == 'n' || next == 't' || next == 's' || next == '\\')) {
            columns.back() += next == 'n' ? '\n' : next == 't' ? '\t' : next == 's' ? ' ' : '\\';
            ++i;
        } else {
            columns.back() += line[i];
        }
    }
    return columns;
}

void read_table(const std::filesystem::path& path, Catalog& catalog) {
    std::ifstream file(path, std::ios::binary);
    std::string text{std::istreambuf_iterator<char>(file), {}};
    if (!file) throw std::runtime_error(path.string() + ": cannot be read");
    try {
        quote(text);
    } catch (const nlohmann::json::exception&) {
        throw std::runtime_error(path.string() + ": not valid UTF-8");
    }
    if (text.compare(0, 3, "\xef\xbb\xbf") == 0) text.erase(0, 3);

    std::size_t number = 0;
    for (std::size_t start = 0; start < text.size();) {
        const std::size_t end = std::min(text.find_first_of("\r\n", start), text.size());
        const std::string_view line = std::string_view(text).substr(start, end - start);
        start = end + (text.compare(end, 2, "\r\n") == 0 ? 2 : 1);
        ++number;
        if (line.empty()) continue;

        const auto refuse = [&](const std::string& why) {
            throw std::runtime_error(path.string() + ":" + std::to_string(number) + ": " + why);
        };
        const std::vector<std::string> columns = split_row(line);
        if (columns.size() != 4 || std::any_of(columns.begin(), columns.end(), blank))
            refuse("expected four nonempty tab-separated columns");
        const std::string& english = columns[0];
        if (catalog.count(english)) refuse("duplicate English text " + quote(english));
        for (const std::string& column : columns) {
            if (column.find('\0') != std::string::npos || column.find("##") != std::string::npos)
                refuse("control or widget ID in translation");
            // A translation may never turn a label into a new printf instruction.
            if (conversions(column) != conversions(english))
                refuse("format mismatch " + quote(english) + " -> " + quote(column));
        }
        catalog[english] = {columns[1], columns[2], columns[3]};
    }
}

}  // namespace

int main(int argc, char** argv) try {
    if (argc < 2) throw std::runtime_error("usage: pack_translations OUTPUT TABLE...");
    Catalog catalog;
    for (int i = 2; i < argc; ++i) read_table(argv[i], catalog);
    std::ofstream output{std::filesystem::path(argv[1])};
    for (const auto& [english, values] : catalog)
        output << '{' << quote(english) << ", {" << quote(values[0]) << ", " << quote(values[1]) << ", "
               << quote(values[2]) << "}},\n";
    if (!output.flush()) throw std::runtime_error(std::string(argv[1]) + ": cannot be written");
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "pack_translations: %s\n", error.what());
    return 1;
}
