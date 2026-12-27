// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "nct3933_board.h"
#include "process_owner.h"
#include <iterator>

namespace druta::ui {
namespace {
constexpr const char* controller = "NCT3933U";
constexpr const char* modes[] = {"Raw outputs (\xC2\xB5" "A)", "GPU / memory / PEX-PLL (mV)"};
bool route_ok(std::int64_t port, std::int64_t addr7) { return port >= 0 && port <= 7 && addr7 >= 0x10 && addr7 <= 0x15; }
bool blank(const std::string& text) { return text.find_first_not_of(" \t\r\n") == std::string::npos; }
std::string key(const Nct3933Board& board) {
    if (blank(board.uuid) && !board.uuid.empty()) throw std::runtime_error("selected GPU UUID is malformed");
    if (!route_ok(board.port, board.addr7)) throw std::runtime_error("NCT3933U controller route is inconsistent");
    return board.uuid.empty() ? std::string{} : ProfileJson{board.uuid, controller, board.port, board.addr7}.dump();
}
bool valid_key(const std::string& text) {
    const auto id = ProfileJson::parse(text, nullptr, false);
    return id.is_array() && id.size() == 4 && id[0].is_string() && !blank(id[0]) && id[1] == controller &&
        id[2].is_number_integer() && id[3].is_number_integer() && route_ok(id[2], id[3]) && id.dump() == text;
}
int mode_index(const ProfileJson& mode) {
    for (int i = 0; i < static_cast<int>(std::size(modes)); ++i) if (mode == modes[i]) return i;
    return -1;
}
ProfileJson read_document(const std::filesystem::path& path) {
    auto document = read_state_file(path);
    if (!document) return {{"version", 1}, {"modes", ProfileJson::object()}};
    const auto version = document->value("version", ProfileJson{});
    bool valid = document->size() == 2 && version.is_number_integer() && version == 1 && document->contains("modes") &&
        (*document)["modes"].is_object();
    if (valid) for (const auto& [id, mode] : (*document)["modes"].items()) valid = valid && valid_key(id) && mode_index(mode) >= 0;
    if (!valid) throw std::runtime_error("invalid NCT3933U board display settings");
    return *document;
}
}
Nct3933Display load_nct3933_display(const std::filesystem::path& path, const Nct3933Board& board) {
    const auto id = key(board);
    if (id.empty()) return Nct3933Display::raw_ua;
    const auto stored = read_document(path)["modes"].value(id, ProfileJson(modes[0]));
    return static_cast<Nct3933Display>(mode_index(stored));
}
bool save_nct3933_display(const std::filesystem::path& path, const Nct3933Board& board, Nct3933Display display) {
    const auto id = key(board);
    if (id.empty()) return false;
    auto document = read_document(path);
    document["modes"][id] = modes[static_cast<int>(display)];
    write_state_file(path, document.dump(2));
    return true;
}
}
