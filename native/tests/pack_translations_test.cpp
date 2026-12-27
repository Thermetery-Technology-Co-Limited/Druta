// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
//
// tools/pack_translations.cpp: what a translation table may contain, and a few
// words the shipped tables must translate.
#include "test.h"

#include <random>

#define main pack_translations_main
#include "../tools/pack_translations.cpp"
#undef main

namespace {

namespace fs = std::filesystem;

struct Table {
    fs::path path = fs::temp_directory_path() / ("druta-translations-" + std::to_string(std::random_device{}()) + ".tsv");
    explicit Table(const std::string& text) { std::ofstream(path, std::ios::binary) << text; }
    ~Table() {
        std::error_code ignored;
        fs::remove(path, ignored);
    }
};
// What is wrong with a table; empty when it is accepted.
std::string refusal(const std::string& text) {
    const Table table(text);
    Catalog catalog;
    try {
        read_table(table.path, catalog);
    } catch (const std::runtime_error& error) {
        return error.what();
    }
    return "";
}
int run(std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), "pack_translations");
    std::vector<char*> argv;
    for (std::string& one : arguments) argv.push_back(one.data());
    return pack_translations_main(static_cast<int>(argv.size()), argv.data());
}

}  // namespace

TEST(translations_rows_are_unescaped_sorted_and_quoted) {
    const Table table("\xef\xbb\xbf" "b %u%%\tb %u%%\t\xe5\x8a\x9f %u%%\tb %u%%\r\n\n"
                      "a\\n\\t\\\\\\s\"\t1\t2\t3");
    const Table output("");
    CHECK_EQ(run({output.path.string(), table.path.string()}), 0);
    std::ifstream written(output.path);
    const std::string text{std::istreambuf_iterator<char>(written), {}};
    CHECK_EQ(text, "{\"a\\n\\t\\\\ \\\"\", {\"1\", \"2\", \"3\"}},\n"
                   "{\"b %u%%\", {\"b %u%%\", \"\xe5\x8a\x9f %u%%\", \"b %u%%\"}},\n");
    // A duplicate, here the same table twice, leaves the previous output alone.
    CHECK_EQ(run({output.path.string(), table.path.string(), table.path.string()}), 1);
    CHECK_EQ(fs::file_size(output.path) > 0, true);
    CHECK_EQ(run({output.path.string(), "missing.tsv"}), 1);
    CHECK_EQ(run({}), 1);
}

TEST(translations_unsafe_or_incomplete_rows_are_refused) {
    const auto row = [](const std::string& translated) {
        return refusal("%u %.3f\t%u %.3f\t" + translated + "\t%u %.3f\n");
    };
    CHECK_EQ(row("%u: %.3f"), "");
    const std::pair<const char*, const char*> cases[] = {
        {"%s", "format mismatch"},          {"%d", "format mismatch"},        {"%n", "format mismatch"},
        {"%g %u", "format mismatch"},       {"%u %.0f", "format mismatch"},   {"%u %.*f", "format mismatch"},
        {"%u %.3f %", "format mismatch"},   {"%u %.3f %%", "format mismatch"}, {"%lu %.3f", "format mismatch"},
        {"%u %.3f ##button", "widget ID"},  {" ", "four nonempty"},           {"\xe3\x80\x80", "four nonempty"},
        {"\\s\\n", "four nonempty"},        {"", "four nonempty"},            {"a\tb", "four nonempty"},
        {"%u %.3f \xff", "not valid UTF-8"}, {"%u %.3f \xed\xa0\x80", "not valid UTF-8"},
    };
    for (const auto& [translated, expected] : cases)
        test::report(row(translated).find(expected) != std::string::npos, __FILE__, __LINE__,
                     std::string("'") + translated + "' gave: " + row(translated));
    CHECK(row(std::string("%u %.3f \0", 9)).find("control") != std::string::npos);
    CHECK(refusal("one\ttwo\tthree\n").find(":1: expected four") != std::string::npos);
    CHECK(refusal("a\t1\t2\t3\r\n\r\na\t1\t2\t3\r\n").find(":3: duplicate") != std::string::npos);
}

TEST(translations_shipped_tables_cover_navigation_and_tuning) {
    Catalog catalog;
    for (const auto& entry : fs::directory_iterator(DRUTA_NATIVE_DIR "/ui/translations"))
        if (entry.path().extension() == ".tsv") read_table(entry.path(), catalog);
    for (const char* phrase : {"Monitor", "Daily tuning", "Advanced", "Timings", "Power limit", "Shunt mod",
                               "Load custom skin...", "Expert profiles", "Contribute", "Unlock controls", "Cancel"}) {
        REQUIRE(catalog.count(phrase));
        // "Monitor" and the like may be the same word in Portuguese, the first column.
        CHECK(catalog[phrase][1] != phrase && catalog[phrase][2] != phrase);
    }
    for (const std::string& value : catalog["XBAR CLOCK"]) CHECK(value.find("XBAR") != std::string::npos);
    CHECK(!catalog.count("SYS") && !catalog.count("XBAR"));
}
