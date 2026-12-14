// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "expert_request.h"
#include "profile_io.h"
#include <memory>

namespace druta::ui {
struct ViewState;
struct SessionSnapshot;
struct ExpertView {
    bool open = false, accepted = false, save_acceptance = false;
    bool refresh_requested = false, loading = false, show_bundled = false;
    std::string source_status, storage_warning, status;
    std::string contribution_status;
    std::vector<ExpertProfile> downloaded;
    char search[128]{};
    std::optional<std::uint16_t> browsed_device;
    bool reveal_selection = true;
    std::size_t selected = 0;
    std::optional<ExpertRequest> mismatch;
    std::shared_ptr<const ExpertRequest> staged;
    std::shared_ptr<const ProfileJson> checked;

    const std::vector<ExpertProfile>& catalog() const;
    void clear_load();
    void replace_catalog(std::vector<ExpertProfile>, const ViewState&);
    bool can_submit(const SessionSnapshot&, const ExpertRequest&) const;
};

bool expert_terms_accepted(const std::wstring& path);
void save_expert_acceptance(const std::wstring& path);
std::wstring expert_terms_path();
float expert_button_width();
void draw_expert_button(ViewState&);
void draw_expert_profiles(ViewState&);
}
