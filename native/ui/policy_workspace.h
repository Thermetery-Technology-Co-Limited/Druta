// Copyright (C) 2026 Thermetery Technology Co Limited
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "scoped_profile.h"
#include <optional>
#include <map>
namespace druta::ui {
// Strict UTF-8, Unicode code points (Python len), no embedded NUL.
size_t policy_label_codepoints(const std::string&);
void validate_policy_label(const std::string&);
// Python-compatible Unicode strip and code-point truncation for explicit
// label-store import/edit normalization. Saved full sources validate first.
std::string normalize_policy_label(const std::string&,bool truncate=false);
// Annotation document is display metadata only. Unknown JSON is retained.
class PolicyAnnotations {
public:
    explicit PolicyAnnotations(ProfileJson document=ProfileJson::object());
    std::string get(const ScopedTarget&,const ScopedCurrent&) const;
    uint64_t revision(const ScopedTarget&,const ScopedCurrent&) const;
    void set(const ScopedTarget&,const ScopedCurrent&,const std::string&);
    // Applies only to fresh, uniquely identified rows of the same reported channel.
    void set_channel(const ScopedSnapshot&,const ScopedKey&,const std::string&);
    const ProfileJson& document() const {return document_;}
    // Puts the labels changed since the last load or save into `stored`, the file as it is
    // now, and continues from the result: another window's labels stay.
    void merge_into(ProfileJson stored);
private: ProfileJson document_,saved_;std::map<std::string,uint64_t> revisions_;uint64_t next_revision_=0;
};
// Merges and writes under a lock. On failure the file and the labels stay as they were.
void save_policy_annotations(const std::wstring& path,PolicyAnnotations&);
enum class PolicyCurrentBand { white,yellow,red,crimson };
struct PolicyCurrentDisplay {double amps=0;uint32_t divisor=1;bool even_split=false;PolicyCurrentBand band=PolicyCurrentBand::white;};
// Input is observed amperes, not a requested policy limit.
std::optional<PolicyCurrentDisplay> policy_current_display(const std::string& note,const std::string& unit,std::optional<double> observed_amps);
size_t import_python_policy_names(const ProfileJson& python_store,const ScopedSnapshot&,PolicyAnnotations&);
struct PolicyMaxRow {ScopedKey key;std::string binding,unit,reason;int64_t before=0,maximum=0;bool included=false;};
struct PolicyMaxPreview {ScopedTarget target;std::vector<PolicyMaxRow> rows;std::optional<ProfileJson> document;std::optional<ScopedPlan> plan;std::string message;};
// Only explicitly selected policy keys are candidates; board and rails are never implicit.
PolicyMaxPreview preview_policy_max(const ScopedSnapshot&,const std::vector<ScopedKey>& selected);
}
