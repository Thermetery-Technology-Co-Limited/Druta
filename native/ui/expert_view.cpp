// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "expert_view.h"
#include "translations.h"
#include "classic_layout.h"
#include "session.h"
#include "ui_view.h"
#include <imgui.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string_view>

namespace druta::ui {
namespace {
constexpr int terms_version = 1;
constexpr char expert_button_label[] = "Expert profiles";
constexpr char terms_title[] = "Before you use expert profiles";
constexpr char mismatch_title[] = "Device ID mismatch";
constexpr ImVec4 gold{1.0f, 0.77f, 0.33f, 1};
constexpr ImVec4 mint{0.37f, 0.89f, 0.73f, 1};
constexpr ImVec4 dim{.65f, .72f, .80f, 1};
constexpr ImVec4 blue{.48f, .79f, 1.f, 1};
constexpr ImVec4 panel{.085f, .123f, .168f, 1};
constexpr ImVec4 ink{.065f, .078f, .09f, 1};

float px(float n) { return n * ImGui::GetStyle().FontScaleDpi; }

void heading(const char* text, float size) {
    ImGui::PushFont(classic_fonts.heading, size);
    ImGui::TextWrapped("%s", text);
    ImGui::PopFont();
}

void same_line_if_fits(float width) {
    const auto& style = ImGui::GetStyle();
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <=
        ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) ImGui::SameLine();
}

bool gold_button(const char* label, float width = 0) {
    ImGui::PushStyleColor(ImGuiCol_Button, gold);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, .87f, .55f, 1));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(.92f, .65f, .21f, 1));
    ImGui::PushStyleColor(ImGuiCol_Text, ink);
    const bool clicked = ImGui::Button(label, {width, 0});
    ImGui::PopStyleColor(4);
    return clicked;
}

void modal_size(float width) {
    const auto* viewport = ImGui::GetMainViewport();
    const auto maximum = ImVec2(viewport->WorkSize.x * .94f, viewport->WorkSize.y * .92f);
    ImGui::SetNextWindowSizeConstraints({std::min(width * ImGui::GetStyle().FontScaleDpi, maximum.x), 0}, maximum);
    ImGui::SetNextWindowPos(viewport->GetWorkCenter(), ImGuiCond_Appearing, {.5f, .5f});
}

bool show_terms() {
    modal_size(560);
    if (!ImGui::BeginPopupModal(tr_label(terms_title), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return false;
    ImGui::PushStyleColor(ImGuiCol_Text, gold);
    heading(tr("Overclocking can permanently damage hardware."), 20);
    ImGui::PopStyleColor();
    ImGui::Spacing();
    ImGui::TextWrapped(tr("A tune that worked on another card can cause crashes, data loss or damage to your GPU "
        "or system. Only [DAILY] profiles are intended for daily use. No profile is guaranteed stable."));
    ImGui::Spacing();
    ImGui::TextWrapped(tr("I accept these risks. To the fullest extent permitted by law, I release the overclockers "
        "who supply these settings from liability for my use of them. I agree to indemnify and hold them harmless "
        "against third-party claims, losses and reasonable legal costs arising from my use, including claims of "
        "their negligence or gross negligence where the law allows. I keep all rights the law does not allow me to waive."));
    ImGui::Spacing();
    ImGui::TextWrapped(tr("Druta comes without warranty under GPLv3. This acknowledgment covers optional expert "
        "settings only and does not change your GPL rights."));
    ImGui::Spacing();
    ImGui::TextWrapped(tr("Opening the catalog checks GitHub for updates. No GPU details are sent."));
    ImGui::Separator();
    if (ImGui::Button(tr("Cancel")) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
    same_line_if_fits(px(260));
    const bool accepted = ImGui::Button(tr("I agree and accept the risks"));
    if (accepted) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    return accepted;
}

std::optional<std::uint16_t> selected_device(const ViewState& view) {
    const auto& s = view.live;
    if (view.preview || !s || !s->data.connected || s->opening || s->identity_mismatch ||
        view.select_slot || view.reconnect_requested || s->selected_slot != s->data.identity.slot) return {};
    return expert_device_id(s->data.identity);
}

void select_for_gpu(ExpertView& e, const ViewState& view) {
    const auto id = selected_device(view);
    e.browsed_device = id;
    e.reveal_selection = true;
    const auto& profiles = e.catalog();
    const auto found = std::find_if(profiles.begin(), profiles.end(),
        [&](const auto& profile) { return profile.device_id == id; });
    e.selected = found == profiles.end() ? 0 : static_cast<size_t>(found - profiles.begin());
}

void show_mismatch(ExpertView& e, const SessionSnapshot* s) {
    modal_size(480);
    if (!ImGui::BeginPopupModal(tr_label(mismatch_title), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    if (!e.mismatch || !s) {
        ImGui::CloseCurrentPopup();
    } else {
        auto& request = *e.mismatch;
        ImGui::TextColored(gold, tr("Load blocked"));
        ImGui::TextWrapped(tr("Written for %s (Device ID %04X)"), request.profile.written_for.c_str(), unsigned(request.profile.device_id));
        ImGui::TextWrapped(tr("Selected %s (Device ID %04X) at %s"), s->data.identity.name, unsigned(request.device_id), request.slot.c_str());
        ImGui::Spacing();
        ImGui::TextWrapped(tr("Different GPUs can have different power and voltage limits. These settings may crash "
            "your system or permanently damage it. Override only to stage this profile once. All other checks remain active."));
        ImGui::Separator();
        if (ImGui::Button(tr("Cancel")) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            e.mismatch.reset();
            ImGui::CloseCurrentPopup();
        } else {
            same_line_if_fits(px(230));
            ImGui::BeginDisabled(s->busy);
            if (ImGui::Button(tr("Override and stage once"))) {
                request.override_mismatch = true;
                e.staged = std::make_shared<const ExpertRequest>(std::move(request));
                e.mismatch.reset();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
        }
    }
    ImGui::EndPopup();
}

// The parser guarantees unique full names within one catalog. Keep indices into
// that catalog so a filtered row can never select a different request by position.
using Groups = std::map<std::pair<bool, std::uint16_t>, std::vector<std::size_t>>;

bool contains_query(std::string_view text, std::string_view query) {
    return std::search(text.begin(), text.end(), query.begin(), query.end(),
        [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); }) != text.end();
}

Groups matching_groups(ExpertView& e, std::optional<std::uint16_t> device) {
    const auto& catalog = e.catalog();
    Groups groups;
    bool visible = false;
    for (std::size_t i = 0; i < catalog.size(); ++i) {
        const auto& p = catalog[i];
        if (e.search[0]) {
            char id[5];
            std::snprintf(id, sizeof(id), "%04X", unsigned(p.device_id));
            const bool clock = !p.rail_only && (contains_query(std::to_string(p.core_mhz), e.search) ||
                                                 contains_query(std::to_string(p.memory_mhz), e.search));
            if (!clock && !contains_query(id, e.search) && !contains_query(p.name(), e.search) &&
                !contains_query(p.vram, e.search)) continue;
        }
        // The connected card comes first. Keep the author's catalog order within each GPU.
        groups[{device != p.device_id, p.device_id}].push_back(i);
        visible |= i == e.selected;
    }
    if (!visible && !groups.empty()) {
        e.clear_load();
        e.selected = groups.begin()->second.front();
        e.reveal_selection = true;
    }
    return groups;
}

void browser_toolbar(ExpertView& e, const ViewState& view) {
    const bool fetching = e.loading || e.refresh_requested;
    const bool bundled = e.show_bundled || e.downloaded.empty();
    const auto source = [&](bool local, const char* label, std::size_t count) {
        const bool active = bundled == local;
        const auto caption = std::string(tr(label)) + "   " + std::to_string(count) + "###" + label;
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(.12f, .29f, .37f, 1));
            ImGui::PushStyleColor(ImGuiCol_Text, mint);
        }
        ImGui::BeginDisabled(!count);
        if (ImGui::Button(caption.c_str()) && !active) {
            e.clear_load();
            e.show_bundled = local;
            select_for_gpu(e, view);
        }
        ImGui::EndDisabled();
        if (active) ImGui::PopStyleColor(2);
    };
    ImGui::BeginDisabled(bool(e.staged));
    ImGui::BeginDisabled(fetching);
    source(false, "GitHub", e.downloaded.size());
    same_line_if_fits(px(120));
    source(true, "Bundled", expert_profiles().size());
    same_line_if_fits(px(180));
    if (ImGui::Button(fetching ? tr("Checking GitHub...") : tr("Refresh from GitHub"))) e.refresh_requested = true;
    ImGui::EndDisabled();
    same_line_if_fits(px(330));
    const float clear_width = ImGui::CalcTextSize(tr("Clear")).x + ImGui::GetStyle().FramePadding.x * 2;
    const bool clear = e.search[0] && ImGui::GetContentRegionAvail().x > clear_width + px(110);
    ImGui::SetNextItemWidth(clear ? -clear_width - ImGui::GetStyle().ItemSpacing.x : -1);
    if (ImGui::InputTextWithHint("##expert-search", tr("Search GPU, author, MHz, cooling, VRAM or ID"),
            e.search, sizeof(e.search), ImGuiInputTextFlags_EscapeClearsAll)) e.reveal_selection = true;
    if (clear) {
        ImGui::SameLine();
        if (ImGui::Button(tr("Clear"))) {
            e.search[0] = 0;
            e.reveal_selection = true;
        }
    }
    ImGui::EndDisabled();
    if (!e.source_status.empty()) ImGui::TextWrapped("%s", e.source_status.c_str());
    if (!e.storage_warning.empty()) ImGui::TextWrapped("%s", tr(e.storage_warning.c_str()));
}

bool contribution_tab() {
    bool contribute = false;
    ImGui::PushStyleColor(ImGuiCol_TabSelectedOverline, gold);
    if (ImGui::BeginTabBar("expert-tabs", ImGuiTabBarFlags_DrawSelectedOverline)) {
        const auto flags = ImGui::IsWindowAppearing() ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
        if (ImGui::BeginTabItem(tr("Profiles"), nullptr, flags)) ImGui::EndTabItem();
        if (ImGui::BeginTabItem(tr("Contribute"))) {
            contribute = true;
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::PopStyleColor();
    return contribute;
}

void show_contribution_guide(ExpertView& e) {
    // The only external destinations are part of the app, independent of downloaded profiles.
    constexpr char guide[] = "https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/expert-profiles/README.md";
    constexpr char catalog[] = "https://github.com/Thermetery-Technology-Co-Limited/Druta/blob/main/expert-profiles/catalog.json";
    const auto open = [&](const char* url) {
        const auto launch = ImGui::GetPlatformIO().Platform_OpenInShellFn;
        e.contribution_status.clear();
        if (!launch || !launch(ImGui::GetCurrentContext(), url))
            e.contribution_status = url;
    };
    ImGui::Spacing();
    heading(tr("Share a GPU tune"), 24);
    ImGui::TextWrapped(tr("Share settings you tested on your own card. Druta's maintainers review each tune on GitHub."));
    ImGui::Spacing();
    if (gold_button(tr("Open guide on GitHub"))) open(guide);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", guide);
    same_line_if_fits(px(190));
    if (ImGui::Button(tr("Open catalog.json"))) open(catalog);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", catalog);
    same_line_if_fits(px(165));
    if (ImGui::Button(tr("Copy guide link"))) {
        ImGui::SetClipboardText(guide);
        e.contribution_status = "Guide link copied.";
    }
    if (e.contribution_status == guide || e.contribution_status == catalog)
        ImGui::TextWrapped(tr("Could not open your browser. Open this link manually.\n%s"), e.contribution_status.c_str());
    else if (!e.contribution_status.empty()) ImGui::TextWrapped("%s", tr(e.contribution_status.c_str()));

    const auto step = [](const char* title, const char* body) {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, blue);
        heading(title, 19);
        ImGui::PopStyleColor();
        ImGui::TextWrapped("%s", body);
    };
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, panel);
    const auto height = std::max(px(170), ImGui::GetContentRegionAvail().y);
    if (ImGui::BeginChild("contribution-steps", {0, height}, ImGuiChildFlags_Borders)) {
        step(tr("1. Copy a profile"),
             tr("Open catalog.json and click the pencil. Choose Fork if GitHub asks. Copy one profile from { to } "
             "and paste it before the final ]. Put a comma between the profiles."));
        step(tr("2. Enter your settings"),
             tr("Use your public name, GPU model, Device ID and cooling tag. Give each tune a unique title, even "
             "when you share several tunes for the same GPU. The guide explains each field and its units."));
        step(tr("3. Send it for review"),
             tr("Choose Commit changes and open a pull request to Druta's main branch. Tell us which test you ran, "
             "how long it ran, the result, and any changes you made to the card."));
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::TextWrapped(tr("Your submission will be public. Leave out serial numbers, GPU UUIDs, private files "
                           "and full Druta backups."));
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

bool profile_row(const ExpertProfile& p, bool selected, bool reveal, bool include_model) {
    const std::string name = p.name();
    const auto byline = "[" + p.cooling + "]  " + p.author + (include_model ? "  /  " + p.written_for : "");
    const auto targets = p.rail_only ? std::string(tr("Rail limits only")) :
        std::to_string(p.core_mhz) + " MHz   /   " + (p.changes_rails() ? tr("NVVDD changes") : tr("Rails unchanged"));
    const auto origin = ImGui::GetCursorScreenPos();
    const float inset = px(12), gap = px(4);
    const float width = ImGui::GetContentRegionAvail().x, wrap = std::max(1.f, width - inset * 2);
    const auto height = [&](const std::string& s) { return ImGui::CalcTextSize(s.c_str(), nullptr, false, wrap).y; };
    const float byline_height = height(byline), target_height = height(targets);
    ImGui::PushFont(classic_fonts.heading, 17.f);
    const float title_height = height(p.title);
    ImGui::PopFont();
    const float h = inset * 2 + gap * 2 + byline_height + title_height + target_height;
    const bool clicked = ImGui::InvisibleButton(name.c_str(), {width, h}, ImGuiButtonFlags_EnableNav);
    if (selected && reveal) ImGui::SetScrollHereY(.5f);
    if (!ImGui::IsItemVisible()) return clicked;
    const bool hovered = ImGui::IsItemHovered();
    auto* draw = ImGui::GetWindowDrawList();
    const ImVec2 end{origin.x + width, origin.y + h};
    const auto fill = selected ? ImVec4(.20f, .185f, .14f, 1) : hovered ? ImVec4(.15f, .22f, .30f, 1) : panel;
    draw->AddRectFilled(origin, end, ImGui::GetColorU32(fill), px(6));
    if (selected || ImGui::IsItemFocused())
        draw->AddRect(origin, end, ImGui::GetColorU32(selected ? gold : blue), px(6));
    ImVec2 pos{origin.x + inset, origin.y + inset};
    const auto line = [&](const std::string& s, ImVec4 color) {
        draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), pos, ImGui::GetColorU32(color), s.c_str(), nullptr, wrap);
    };
    line(byline, p.daily() ? mint : gold);
    pos.y += byline_height + gap;
    ImGui::PushFont(classic_fonts.heading, 17.f);
    line(p.title, ImGui::GetStyleColorVec4(ImGuiCol_Text));
    ImGui::PopFont();
    pos.y += title_height + gap;
    line(targets, dim);
    return clicked;
}

void profile_list(ExpertView& e, const Groups& groups) {
    const auto& catalog = e.catalog();
    ImGui::BeginDisabled(bool(e.staged));
    const bool at_top = e.selected == groups.begin()->second.front();
    if (at_top && e.reveal_selection) ImGui::SetScrollY(0);
    for (const auto& [gpu, rows] : groups) {
        const auto& model = catalog[rows.front()].written_for;
        ImGui::PushStyleColor(ImGuiCol_Text, gpu.first ? blue : mint);
        heading(model.c_str(), 21);
        ImGui::PopStyleColor();
        same_line_if_fits(px(310));
        ImGui::PushTextWrapPos();
        ImGui::TextDisabled(rows.size() == 1 ? tr("%04X   /   %zu profile%s") : tr("%04X   /   %zu profiles%s"),
            unsigned(gpu.second), rows.size(), gpu.first ? "" : tr("   /   Selected GPU"));
        ImGui::PopTextWrapPos();
        for (const auto index : rows) {
            const auto& p = catalog[index];
            if (profile_row(p, index == e.selected, !at_top && e.reveal_selection, p.written_for != model) && e.selected != index) {
                e.clear_load();
                e.selected = index;
            }
        }
        ImGui::Spacing();
    }
    ImGui::EndDisabled();
    e.reveal_selection = false;
}

void show_details(const ExpertProfile& p) {
    heading(p.name().c_str(), 22);
    ImGui::PushTextWrapPos();
    ImGui::TextColored(p.daily() ? mint : gold, "%s", p.daily() ?
        tr("Daily use intended. Stability depends on your system.") : tr("Not daily stable. For benchmarking only."));
    ImGui::PopTextWrapPos();
    ImGui::TextWrapped(tr("Written for %s   /   Device ID %04X%s"), p.written_for.c_str(), unsigned(p.device_id),
        p.vram.empty() ? "" : (tr("   /   VRAM used   ") + p.vram).c_str());

    ImGui::Spacing();
    ImGui::SeparatorText(tr("Requested settings"));
    if (p.rail_only) {
        ImGui::TextWrapped(tr("Rail limits only   /   XOC %s"), p.xoc ? tr("on") : tr("off"));
    } else {
        const int columns = ImGui::GetContentRegionAvail().x >= px(440) ? 3 : 2;
        if (ImGui::BeginTable("targets", columns, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_BordersInnerV)) {
            const auto metric = [](const char* label, const std::string& value) {
                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text, dim);
                ImGui::TextWrapped("%s", label);
                ImGui::PopStyleColor();
                ImGui::PushStyleColor(ImGuiCol_Text, blue);
                heading(value.c_str(), 18);
                ImGui::PopStyleColor();
            };
            char voltage[32];
            std::snprintf(voltage, sizeof(voltage), "%.7g mV", p.deflatten_uv / 1000.0);
            metric(tr("Core"), std::to_string(p.core_mhz) + " MHz");
            metric(tr("Memory (true)"), std::to_string(p.memory_mhz) + " MHz");
            metric(tr("Power limit"), std::to_string(p.power_w) + " W");
            metric(tr("De-flatten"), voltage);
            metric(tr("Cooling"), tr(p.fan_text().c_str()));
            metric("XOC", p.xoc ? tr("On") : tr("Off"));
            ImGui::EndTable();
        }
    }
    ImGui::Spacing();
    if (p.changes_rails()) {
        ImGui::TextColored(gold, tr("Changes NVVDD limits"));
        const auto limit = [](const char* name, int uv) {
            if (uv) ImGui::TextWrapped("%s   %.*f V", name, uv % 1000 ? 6 : 3, uv / 1e6);
            else ImGui::TextWrapped(tr("%s   Unchanged"), name);
        };
        same_line_if_fits(px(340));
        limit("Vrel", p.vrel_uv);
        same_line_if_fits(px(185));
        limit("Alt-rel", p.alt_rel_uv);
        ImGui::TextWrapped(tr("These limits use estimated references. Actual voltage may differ. "
                           "Voltage boost and offsets stay unchanged."));
    } else {
        ImGui::TextColored(blue, tr("Rails unchanged"));
        ImGui::TextWrapped(tr("Start with stock rail voltages. Druta leaves previous limits in place. "
                           "The curve sets a target and does not lock voltage or change voltage boost."));
    }
    if (!p.description.empty()) {
        ImGui::SeparatorText(tr("Description"));
        ImGui::TextWrapped("%s", p.description.c_str());
    }
    if (!p.about.empty()) {
        ImGui::SeparatorText(tr("About the author"));
        ImGui::TextWrapped("%s", p.about.c_str());
    }
}

struct ReviewModes {
    bool xoc_matches;
    bool rail_ready;
};

ReviewModes review_modes(ExpertView& e, const SessionSnapshot& s) {
    const auto& profile = e.staged->profile;
    const bool xoc_matches = s.data.xoc_known && s.data.xoc_enabled == profile.xoc;
    const bool rail_ready = !profile.changes_rails() || (s.data.rail_mode_known && s.data.rail_mode_enabled);
    if (e.checked && (!xoc_matches || !rail_ready)) {
        e.checked.reset();
        e.status = "Session mode changed. Run preflight again.";
    }
    return {xoc_matches, rail_ready};
}

void show_review(ViewState& view, bool busy, ReviewModes modes) {
    auto& e = view.experts;
    const auto& s = *view.live;
    const auto& request = *e.staged;
    const auto* hold = hold_write_blocker(s.data.tuning);
    if (request.override_mismatch) ImGui::TextColored(gold, tr("Device ID override for this load only"));
    const auto [xoc_matches, rail_ready] = modes;
    const auto mode = [&](const char* label, Command::Operation op, bool known, bool enabled) {
        ImGui::BeginDisabled(busy || !known || (!view.controls_unlocked && !enabled));
        if (ImGui::Checkbox(label, &enabled)) {
            Command c;
            c.operation = op;
            c.enabled = enabled;
            view.commands.push_back(c);
            e.checked.reset();
            e.status.clear();
        }
        ImGui::EndDisabled();
    };
    mode(tr("XOC session mode"), Command::Operation::set_xoc, s.data.xoc_known, s.data.xoc_enabled);
    if (request.profile.changes_rails()) {
        same_line_if_fits(px(130));
        mode(tr("Rail limits"), Command::Operation::set_rail_mode, s.data.rail_mode_known, s.data.rail_mode_enabled);
    }
    same_line_if_fits(px(230));
    ImGui::TextDisabled(tr("Undo keeps session modes."));
    if (!s.data.xoc_known) ImGui::TextWrapped(tr("XOC state is unavailable. Refresh the GPU and try again."));
    else if (!xoc_matches) ImGui::TextWrapped(tr("Turn XOC %s to match this profile. XOC expands the session's request ranges."),
        request.profile.xoc ? tr("on") : tr("off"));
    if (!rail_ready) ImGui::TextWrapped(s.data.rail_mode_known ?
        tr("Enable Rail limits for preflight, Apply and Undo.") : tr("Rail limits mode is unavailable. Refresh the GPU and try again."));
    if (hold) ImGui::TextWrapped("%s", tr(hold));
    if (!view.controls_unlocked) ImGui::TextWrapped(tr("Unlock tuning controls to apply this profile."));
    if (!e.status.empty()) ImGui::TextWrapped("%s", tr(e.status.c_str()));
    ImGui::BeginDisabled(busy || !xoc_matches || !rail_ready || hold);
    if (ImGui::Button(tr("Preflight"))) {
        e.checked.reset();
        view.profile_catalog_intents.push_back({ProfileCatalogIntent::Operation::preflight, {}, {}, {}, {}, e.staged});
    }
    same_line_if_fits(px(200));
    ImGui::BeginDisabled(!view.controls_unlocked || !e.checked);
    if (gold_button(tr("Apply expert profile")))
        view.profile_catalog_intents.push_back({ProfileCatalogIntent::Operation::apply, {}, *e.checked, {}, {}, e.staged});
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    same_line_if_fits(px(100));
    if (ImGui::Button(tr("Discard"))) e.clear_load();
}
}

std::wstring expert_terms_path() {
    const auto native = discover_profile_directories().front();
    return (std::filesystem::path(native.path).parent_path() / L"expert-terms.json").wstring();
}
bool expert_terms_accepted(const std::wstring& path) {
    try {
        const auto value = read_profile(path, 1024);
        return value == ProfileJson{{"version", terms_version}, {"accepted", true}};
    } catch (const std::exception&) { return false; }
}
void save_expert_acceptance(const std::wstring& path) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    write_profile(path, {{"version", terms_version}, {"accepted", true}});
}

const std::vector<ExpertProfile>& ExpertView::catalog() const {
    return show_bundled || downloaded.empty() ? expert_profiles() : downloaded;
}
void ExpertView::clear_load() {
    mismatch.reset();
    staged.reset();
    checked.reset();
    status.clear();
}
void ExpertView::replace_catalog(std::vector<ExpertProfile> profiles, const ViewState& view) {
    if (profiles.empty()) return;
    const auto& previous = catalog()[selected];
    const auto name = previous.name();
    const auto id = previous.device_id;
    const bool had_match = std::any_of(catalog().begin(), catalog().end(),
        [&](const auto& p) { return p.device_id == browsed_device; });
    const auto previous_device = browsed_device;
    clear_load();
    downloaded = std::move(profiles);
    show_bundled = false;
    select_for_gpu(*this, view);
    // A refresh may reorder entries or change settings. Preserve only the
    // preview, never the staged request or prior preflight result.
    if (browsed_device != previous_device || (!had_match && downloaded[selected].device_id == browsed_device)) return;
    const auto found = std::find_if(downloaded.begin(), downloaded.end(), [&](const auto& p) {
        return p.device_id == id && p.name() == name;
    });
    if (found != downloaded.end()) selected = static_cast<std::size_t>(found - downloaded.begin());
}
bool ExpertView::can_submit(const SessionSnapshot& s, const ExpertRequest& request) const {
    return accepted && open && staged.get() == &request && s.generation == request.generation &&
        s.selected_slot == request.slot && s.data.connected && !s.opening && !s.busy && !s.identity_mismatch &&
        request.matches(s.data.identity);
}

float expert_button_width() {
    return ImGui::CalcTextSize(tr(expert_button_label)).x + 2 * ImGui::GetStyle().FramePadding.x + px(21);
}

void draw_expert_button(ViewState& view) {
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, px(5));
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, {1, .5f});
    if (gold_button(tr(expert_button_label), expert_button_width())) view.profile_catalog_view.open_experts = true;
    ImGui::PopStyleVar(2);
    // Draw the cup directly so Classic and Focused need no extra icon font.
    const float x = ImGui::GetItemRectMin().x + ImGui::GetStyle().FramePadding.x + px(8);
    const float y = (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * .5f;
    const auto pt = [&](float dx, float dy) { return ImVec2(x + px(dx), y + px(dy)); };
    auto* draw = ImGui::GetWindowDrawList();
    const auto color = ImGui::GetColorU32(ink);
    draw->AddRect(pt(-7,-5), pt(7,0), color, px(2), px(1.4f), ImDrawFlags_RoundCornersBottom);
    draw->AddRectFilled(pt(-4.5f,-7), pt(4.5f,2), color, px(4), ImDrawFlags_RoundCornersBottom);
    draw->AddLine(pt(0,1), pt(0,5), color, px(2));
    draw->AddRectFilled(pt(-4,5), pt(4,7), color, px(1));
    if (!view.experts.open && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
        ImGui::SetTooltip(tr("Browse overclockers' GPU tunes from Druta's GitHub catalog."));
}

void draw_expert_profiles(ViewState& view) {
    auto& e = view.experts;
    bool requested = view.profile_catalog_view.open_experts;
    view.profile_catalog_view.open_experts = false;
    if (!e.accepted) {
        if (requested) ImGui::OpenPopup(tr_label(terms_title));
        if (!show_terms()) return;
        e.save_acceptance = e.accepted = requested = true;
    }
    if (requested) {
        if (!e.open) {
            e.search[0] = 0;
            e.contribution_status.clear();
            select_for_gpu(e, view);
            if (!e.loading) e.refresh_requested = true;
        }
        e.open = true;
        ImGui::SetNextWindowFocus();
    }
    if (!e.open) return;
    const auto device = selected_device(view);
    const auto& s = view.live;
    const bool busy = !device || s->busy;
    const auto* target = e.mismatch ? &*e.mismatch : e.staged.get();
    if (target && (!device || s->generation != target->generation || s->selected_slot != target->slot ||
                   s->data.identity.uuid != target->uuid || *device != target->device_id)) {
        e.clear_load();
        e.status = "The GPU session changed. Load the profile again.";
    }
    if (device && e.browsed_device != device) {
        e.search[0] = 0;
        select_for_gpu(e, view);
    }
    // A checked plan can become invalid while its controls are hidden on Contribute.
    const auto modes = e.staged ? review_modes(e, *s) : ReviewModes{};
    const auto* vp = ImGui::GetMainViewport();
    const ImVec2 maximum{vp->WorkSize.x * .96f, vp->WorkSize.y * .94f};
    ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, {.5f, .5f});
    ImGui::SetNextWindowSizeConstraints({std::min(px(460), maximum.x), std::min(px(475), maximum.y)}, maximum);
    ImGui::SetNextWindowSize({std::min(px(1000), maximum.x), std::min(px(750), maximum.y)}, ImGuiCond_FirstUseEver);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {px(16), px(13)});
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {px(12), px(7)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {px(9), px(7)});
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {px(8), px(5)});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, px(5));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, px(7));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(.048f, .072f, .106f, 1));
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(.115f, .175f, .24f, 1));
    ImGui::PushStyleColor(ImGuiCol_TitleBg, panel);
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(.19f, .26f, .33f, 1));
    ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(.19f, .26f, .33f, 1));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, dim);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, panel);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(.14f, .20f, .27f, 1));
    const bool visible = ImGui::Begin(tr_label("Expert profiles###druta_experts"), &e.open, ImGuiWindowFlags_NoCollapse);
    if (visible && contribution_tab()) {
        show_contribution_guide(e);
    } else if (visible) {
        browser_toolbar(e, view);
        ImGui::Separator();
        const auto groups = matching_groups(e, device);
        const auto available = ImGui::GetContentRegionAvail();
        const bool split = available.x >= px(640);
        const float footer = e.staged ? px(210) : px(90);
        const float height = std::max(available.y - footer, px(split ? 200.f : 340.f));
        const float list_width = split ? std::clamp(available.x * .33f, px(240), px(400)) : 0.f;
        const float list_height = split ? height : std::clamp(height * .40f, px(155), px(240));
        if (groups.empty()) {
            ImGui::Spacing();
            heading(tr("No matching profiles"), 20);
            ImGui::TextWrapped(tr("Try another GPU, author or cooling tag, or clear the search."));
        } else {
            const bool reveal = e.reveal_selection;
            const auto before = e.selected;
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(.059f, .088f, .124f, 1));
            if (ImGui::BeginChild("expert-list", {list_width, list_height}, ImGuiChildFlags_Borders))
                profile_list(e, groups);
            ImGui::EndChild();
            ImGui::PopStyleColor();
            if (split) ImGui::SameLine();
            const auto& profile = e.catalog()[e.selected];
            ImGui::PushStyleColor(ImGuiCol_ChildBg, panel);
            if (ImGui::BeginChild("expert-details", {0, split ? height : height - list_height}, ImGuiChildFlags_Borders)) {
                if (reveal || e.selected != before) ImGui::SetScrollY(0);
                show_details(profile);
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::Separator();
            if (device) {
                const bool match = *device == profile.device_id;
                ImGui::TextColored(match ? mint : gold, "%s", match ? tr("Device ID matches") : tr("Device ID mismatch"));
                same_line_if_fits(px(320));
                ImGui::TextWrapped("%s  /  %04X  /  %s", s->data.identity.name, unsigned(*device), s->selected_slot.c_str());
            } else {
                ImGui::TextWrapped("%s", view.preview ? tr("Preview only. Connect a GPU to load a profile.") :
                    tr("Select a connected GPU with a verified Device ID to load a profile."));
            }
            if (e.staged) {
                ImGui::SeparatorText(e.checked ? tr("Preflight complete") : tr("Staged for review"));
                show_review(view, busy, modes);
            } else {
                if (!e.status.empty()) ImGui::TextWrapped("%s", tr(e.status.c_str()));
                ImGui::BeginDisabled(busy || e.loading || e.refresh_requested);
                if (gold_button(tr("Load for review"))) {
                    e.clear_load();
                    ExpertRequest candidate{profile, s->generation, s->selected_slot, s->data.identity.uuid, *device};
                    if (*device != profile.device_id) {
                        e.mismatch = std::move(candidate);
                        ImGui::OpenPopup(tr_label(mismatch_title));
                    } else e.staged = std::make_shared<const ExpertRequest>(std::move(candidate));
                }
                ImGui::EndDisabled();
                same_line_if_fits(px(285));
                ImGui::TextDisabled(tr("Loading does not change settings."));
            }
        }
        show_mismatch(e, s.get());
    }
    ImGui::End();
    ImGui::PopStyleColor(8);
    ImGui::PopStyleVar(6);
    if (!e.open) e.clear_load();
}
}
