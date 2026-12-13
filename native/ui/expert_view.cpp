// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#include "expert_view.h"
#include "session.h"
#include "ui_view.h"
#include <imgui.h>
#include <algorithm>
#include <filesystem>

namespace druta::ui {
namespace {
constexpr int terms_version = 1;
constexpr char terms_title[] = "Before you use expert profiles";
constexpr char mismatch_title[] = "Device ID mismatch";
constexpr ImVec4 gold{1.0f, 0.77f, 0.33f, 1};
constexpr ImVec4 mint{0.37f, 0.89f, 0.73f, 1};

void modal_size(float width) {
    const auto* viewport = ImGui::GetMainViewport();
    const auto maximum = ImVec2(viewport->WorkSize.x * .94f, viewport->WorkSize.y * .92f);
    ImGui::SetNextWindowSizeConstraints({std::min(width * ImGui::GetStyle().FontScaleDpi, maximum.x), 0}, maximum);
    ImGui::SetNextWindowPos(viewport->GetWorkCenter(), ImGuiCond_Appearing, {.5f, .5f});
}

bool show_terms() {
    modal_size(560);
    if (!ImGui::BeginPopupModal(terms_title, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return false;
    ImGui::TextColored(gold, "Overclocking can permanently damage hardware.");
    ImGui::Spacing();
    ImGui::TextWrapped("A tune that worked on another card can cause crashes, data loss or damage to your GPU "
        "or system. Only [DAILY] profiles are intended for daily use. No profile is guaranteed stable.");
    ImGui::Spacing();
    ImGui::TextWrapped("I accept these risks. To the fullest extent permitted by law, I release the overclockers "
        "who supply these settings from liability for my use of them. I agree to indemnify and hold them harmless "
        "against third-party claims, losses and reasonable legal costs arising from my use, including claims of "
        "their negligence or gross negligence where the law allows. I keep all rights the law does not allow me to waive.");
    ImGui::Spacing();
    ImGui::TextWrapped("Druta comes without warranty under GPLv3. This acknowledgment covers optional expert "
        "settings only and does not change your GPL rights.");
    ImGui::Spacing();
    ImGui::TextWrapped("Opening the catalog checks GitHub for updates. No GPU details are sent.");
    ImGui::Separator();
    if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
    ImGui::SameLine();
    const bool accepted = ImGui::Button("I agree and accept the risks");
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
    const auto& profiles = e.catalog();
    const auto found = std::find_if(profiles.begin(), profiles.end(),
        [&](const auto& profile) { return profile.device_id == id; });
    e.selected = found == profiles.end() ? 0 : static_cast<size_t>(found - profiles.begin());
}

void show_mismatch(ExpertView& e, const SessionSnapshot* s) {
    modal_size(480);
    if (!ImGui::BeginPopupModal(mismatch_title, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    if (!e.mismatch || !s) {
        ImGui::CloseCurrentPopup();
    } else {
        auto& request = *e.mismatch;
        ImGui::TextColored(gold, "Load blocked");
        ImGui::TextWrapped("Written for %s (Device ID %04X)", request.profile.written_for.c_str(), unsigned(request.profile.device_id));
        ImGui::TextWrapped("Selected %s (Device ID %04X) at %s", s->data.identity.name, unsigned(request.device_id), request.slot.c_str());
        ImGui::Spacing();
        ImGui::TextWrapped("Different GPUs can have different power and voltage limits. These settings may crash "
            "your system or permanently damage it. Override only to stage this profile once. All other checks remain active.");
        ImGui::Separator();
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            e.mismatch.reset();
            ImGui::CloseCurrentPopup();
        } else {
            ImGui::SameLine();
            ImGui::BeginDisabled(s->busy);
            if (ImGui::Button("Override and stage once")) {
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

void show_details(const ExpertProfile& p) {
    ImGui::PushTextWrapPos();
    ImGui::TextColored(p.daily() ? mint : gold, "%s", p.name().c_str());
    ImGui::TextColored(p.daily() ? mint : gold, "%s", p.daily() ?
        "Daily use intended. Stability depends on your system." : "Not daily stable. For benchmarking only.");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    const auto row = [](const char* key, const std::string& value) {
        if (value.empty()) return;
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", key);
        ImGui::TableNextColumn();
        ImGui::TextWrapped("%s", value.c_str());
    };
    if (ImGui::BeginTable("expert-details", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("Field", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("About the author").x);
        ImGui::TableSetupColumn("Details", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        row("Written for", p.written_for);
        row("VRAM used", p.vram);
        row("About the author", p.about);
        row("Description", p.description);
        ImGui::EndTable();
    }
    ImGui::Spacing();
    ImGui::SeparatorText("Requested settings");
    if (p.rail_only) {
        ImGui::TextWrapped("Rail limits only   /   XOC %s", p.xoc ? "on" : "off");
    } else {
        ImGui::TextWrapped("%d MHz core   /   %d MHz memory (true)   /   %s", p.core_mhz, p.memory_mhz, p.fan_text().c_str());
        ImGui::TextWrapped("%d W power limit   /   XOC %s   /   De-flatten to %.7g mV",
            p.power_w, p.xoc ? "on" : "off", p.deflatten_uv / 1000.0);
    }
    if (p.changes_rails()) {
        ImGui::TextColored(gold, "Changes NVVDD limits");
        const auto limit = [](const char* name, int uv) {
            if (uv) ImGui::TextWrapped("%s   %.*f V", name, uv % 1000 ? 6 : 3, uv / 1e6);
        };
        limit("Vrel", p.vrel_uv);
        limit("Alt-rel", p.alt_rel_uv);
        ImGui::TextWrapped("These ceilings use this card's estimated references. Actual voltage may differ. "
                           "Voltage boost and offsets stay unchanged.");
    } else {
        ImGui::TextWrapped("Start with stock rail voltages. Druta leaves the rails unchanged and cannot verify all physical voltages.");
        ImGui::TextWrapped("The curve sets a target. It does not lock voltage or change voltage boost.");
    }
}

void show_review(ViewState& view, bool busy) {
    auto& e = view.experts;
    const auto& s = *view.live;
    const auto& request = *e.staged;
    const auto* hold = hold_write_blocker(s.data.tuning);
    if (request.override_mismatch) ImGui::TextColored(gold, "Device ID override for this load only");
    const bool xoc_matches = s.data.xoc_known && s.data.xoc_enabled == request.profile.xoc;
    const bool needs_rails = request.profile.changes_rails();
    const bool rail_ready = !needs_rails || (s.data.rail_mode_known && s.data.rail_mode_enabled);
    if ((!xoc_matches || !rail_ready) && e.checked) {
        e.checked.reset();
        e.status = "Session mode changed. Run preflight again.";
    }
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
    mode("XOC session mode", Command::Operation::set_xoc, s.data.xoc_known, s.data.xoc_enabled);
    if (needs_rails) {
        ImGui::SameLine();
        mode("Rail limits", Command::Operation::set_rail_mode, s.data.rail_mode_known, s.data.rail_mode_enabled);
    }
    ImGui::SameLine();
    ImGui::TextDisabled("Undo keeps session modes.");
    if (!s.data.xoc_known) ImGui::TextWrapped("XOC state is unavailable. Refresh the GPU and try again.");
    else if (!xoc_matches) ImGui::TextWrapped("Turn XOC %s to match this profile. XOC expands the session's request ranges.",
        request.profile.xoc ? "on" : "off");
    if (!rail_ready) ImGui::TextWrapped(s.data.rail_mode_known ?
        "Enable Rail limits for preflight, Apply and Undo." : "Rail limits mode is unavailable. Refresh the GPU and try again.");
    if (hold) ImGui::TextWrapped("%s", hold);
    if (!view.controls_unlocked) ImGui::TextWrapped("Unlock tuning controls to apply this profile.");
    if (!e.status.empty()) ImGui::TextWrapped("%s", e.status.c_str());
    ImGui::BeginDisabled(busy || !xoc_matches || !rail_ready || hold);
    if (ImGui::Button("Preflight")) {
        e.checked.reset();
        view.profile_catalog_intents.push_back({ProfileCatalogIntent::Operation::preflight, {}, {}, {}, {}, e.staged});
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!view.controls_unlocked || !e.checked);
    if (ImGui::Button("Apply expert profile"))
        view.profile_catalog_intents.push_back({ProfileCatalogIntent::Operation::apply, {}, *e.checked, {}, {}, e.staged});
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Discard")) e.clear_load();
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
    clear_load();
    downloaded = std::move(profiles);
    show_bundled = false;
    select_for_gpu(*this, view);
}
bool ExpertView::can_submit(const SessionSnapshot& s, const ExpertRequest& request) const {
    return accepted && open && staged.get() == &request && s.generation == request.generation &&
        s.selected_slot == request.slot && s.data.connected && !s.opening && !s.busy && !s.identity_mismatch &&
        request.matches(s.data.identity);
}

void draw_expert_button(ViewState& view) {
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5 * ImGui::GetStyle().FontScaleDpi);
    ImGui::PushStyleColor(ImGuiCol_Button, gold);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, .87f, .55f, 1));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(.92f, .65f, .21f, 1));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(.09f, .08f, .07f, 1));
    if (ImGui::Button(expert_button_label)) view.profile_catalog_view.open_experts = true;
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Browse overclockers' GPU tunes from Druta's GitHub catalog.");
}

void draw_expert_profiles(ViewState& view) {
    auto& e = view.experts;
    bool requested = view.profile_catalog_view.open_experts;
    view.profile_catalog_view.open_experts = false;
    if (!e.accepted) {
        if (requested) ImGui::OpenPopup(terms_title);
        if (!show_terms()) return;
        e.save_acceptance = e.accepted = requested = true;
    }
    if (requested) {
        if (!e.open) {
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
    const auto* vp = ImGui::GetMainViewport();
    const float dpi = ImGui::GetStyle().FontScaleDpi;
    ImGui::SetNextWindowPos(vp->GetWorkCenter(), ImGuiCond_Appearing, {.5f, .5f});
    ImGui::SetNextWindowSize({std::min(700 * dpi, vp->WorkSize.x * .94f),
                              std::min(595 * dpi, vp->WorkSize.y * .92f)}, ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Expert profiles###druta_experts", &e.open, ImGuiWindowFlags_NoCollapse)) {
        ImGui::BeginDisabled(e.loading || e.refresh_requested || bool(e.staged));
        if (ImGui::Button("Refresh from GitHub")) e.refresh_requested = true;
        if (!e.downloaded.empty()) {
            ImGui::SameLine();
            if (ImGui::Button(e.show_bundled ? "Show GitHub profiles" : "Show bundled profiles")) {
                e.clear_load();
                e.show_bundled = !e.show_bundled;
                select_for_gpu(e, view);
            }
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (e.loading || e.refresh_requested) ImGui::TextDisabled("Checking GitHub...");
        else if (e.show_bundled || e.downloaded.empty()) ImGui::TextDisabled("Bundled catalog");
        else ImGui::TextColored(mint, "GitHub  /  main");
        if (!e.source_status.empty()) ImGui::TextWrapped("%s", e.source_status.c_str());
        if (!e.storage_warning.empty()) ImGui::TextWrapped("%s", e.storage_warning.c_str());
        const auto& catalog = e.catalog();
        if (catalog.size() > 1) {
            ImGui::SetNextItemWidth(-1);
            if (ImGui::BeginCombo("##expert-list", catalog[e.selected].name().c_str(), ImGuiComboFlags_HeightLarge)) {
                for (size_t i = 0; i < catalog.size(); ++i) {
                    if (ImGui::Selectable(catalog[i].name().c_str(), i == e.selected)) {
                        e.clear_load();
                        e.selected = i;
                    }
                }
                ImGui::EndCombo();
            }
        }
        ImGui::Separator();
        const auto& profile = catalog[e.selected];
        show_details(profile);
        ImGui::Spacing();
        ImGui::SeparatorText(e.staged ? "Staged for review" : "Target GPU");
        if (device) ImGui::TextWrapped("%s  /  %s  /  Device ID %04X  /  Profile Device ID %04X",
            s->data.identity.name, s->selected_slot.c_str(), unsigned(*device), unsigned(profile.device_id));
        else ImGui::TextWrapped("Profile Device ID %04X. Select a connected GPU with a verified Device ID to load.", unsigned(profile.device_id));
        if (e.staged) show_review(view, busy);
        else {
            if (!e.status.empty()) ImGui::TextWrapped("%s", e.status.c_str());
            ImGui::BeginDisabled(busy || e.loading || e.refresh_requested);
            if (ImGui::Button("Load for review")) {
                e.clear_load();
                ExpertRequest candidate{profile, s->generation, s->selected_slot, s->data.identity.uuid, *device};
                if (*device != profile.device_id) {
                    e.mismatch = std::move(candidate);
                    ImGui::OpenPopup(mismatch_title);
                } else e.staged = std::make_shared<const ExpertRequest>(std::move(candidate));
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled("Loading does not change settings.");
        }
        show_mismatch(e, s.get());
    }
    ImGui::End();
    if (!e.open) e.clear_load();
}
}
