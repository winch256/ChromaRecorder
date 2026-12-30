// Copyright (c) 2026 FonPhone
// This program and the accompanying materials are made available under
// the terms of the Eclipse Public License 2.0 which is available at
// https://www.eclipse.org/legal/epl-2.0/
// SPDX-License-Identifier: EPL-2.0

#pragma once

#include <Geode/loader/SettingV3.hpp>

#include <memory>
#include <string>

namespace chroma_recorder {

/// Custom Geode setting for the ffmpeg encoder option string. The stored value
/// is still a plain JSON string, so the setting key and existing config entries
/// stay unchanged; only the settings-menu presentation is replaced.
class FfmpegOptionsSettingV3 final : public geode::SettingBaseValueV3<std::string, std::string_view> {
public:
    static geode::Result<std::shared_ptr<geode::SettingV3>> parse(
        std::string key,
        std::string modID,
        matjson::Value const& json
    );

    geode::SettingNodeV3* createNode(float width) override;
};

} // namespace chroma_recorder
