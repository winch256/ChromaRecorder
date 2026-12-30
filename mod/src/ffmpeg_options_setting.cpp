// Copyright (c) 2026 FonPhone
// This program and the accompanying materials are made available under
// the terms of the Eclipse Public License 2.0 which is available at
// https://www.eclipse.org/legal/epl-2.0/
// SPDX-License-Identifier: EPL-2.0

#include "ffmpeg_options_setting.hpp"

#include <Geode/Geode.hpp>
#include <Geode/ui/Button.hpp>
#include <Geode/ui/Style.hpp>
#include <Geode/ui/TextInput.hpp>

#include "../../shared/protocol.hpp"

#include <algorithm>
#include <string>

using namespace geode::prelude;

namespace chroma_recorder {
namespace {

constexpr float kHeaderHeight = 30.f;
constexpr float kGap = 4.f;
constexpr float kInputHeight = 112.f;
constexpr float kBottomPadding = 10.f;
constexpr float kExpandedHeight = kHeaderHeight + kGap + kInputHeight + kBottomPadding;
constexpr float kButtonScale = 0.45f;

class FfmpegOptionsSettingNodeV3 final : public SettingValueNodeV3<FfmpegOptionsSettingV3> {
private:
    TextInput* m_input = nullptr;
    Button* m_editButton = nullptr;
    Button* m_collapseButton = nullptr;
    float m_width = 0.f;
    bool m_expanded = false;

    static Button* makeButton(char const* text, Button::ButtonCallback callback) {
        auto* button = Button::createWithNode(createGeodeButton(text, false), std::move(callback));
        button->setScale(kButtonScale);
        return button;
    }

    static std::string validationError(std::string const& value) {
        if (value.empty()) {
            return "Encode options cannot be empty";
        }
        if (value.size() > protocol::kEncodeOptionsCapacity) {
            return fmt::format(
                "Encode options are {} bytes; maximum is {}",
                value.size(),
                protocol::kEncodeOptionsCapacity
            );
        }
        return {};
    }

    void applyExpandedState() {
        if (m_input) m_input->setVisible(m_expanded);
        if (m_editButton) m_editButton->setVisible(!m_expanded);
        if (m_collapseButton) m_collapseButton->setVisible(m_expanded);

        float height = m_expanded ? kExpandedHeight : kHeaderHeight;
        if (this->getContentHeight() != height) {
            this->setContentSize({m_width, height});
        }
    }

    void setExpanded(bool expanded, cocos2d::CCNode* invoker) {
        if (m_expanded == expanded) return;
        m_expanded = expanded;
        if (!expanded && m_input) {
            m_input->unfocus();
        }
        this->applyExpandedState();
        // The settings popup relayouts its list on value-change events, not on
        // SettingNodeSizeChangeEvent, so reuse markChanged to make it reflow.
        // The node's actual value is unchanged, so this never marks it dirty.
        this->markChanged(invoker);
    }

    bool init(std::shared_ptr<FfmpegOptionsSettingV3> setting, float width) {
        if (!SettingValueNodeV3::init(setting, width)) return false;

        m_width = width;

        m_input = TextInput::createMultiline(
            {std::max(40.f, width - 24.f), kInputHeight},
            "Enter ffmpeg encoder options...",
            "chatFont.fnt"
        );
        m_input->setID("ffmpeg-options-input");
        m_input->setWrap(true);
        m_input->setFontScale(0.45f);
        m_input->setPlaceholderScale(0.45f);
        m_input->setString(setting->getValue());
        m_input->setCallback([this](std::string const& value) {
            this->setValue(value, m_input);
        });
        this->addChildAtPosition(
            m_input,
            Anchor::TopLeft,
            {12.f, -(kHeaderHeight + kGap)},
            {0.f, 1.f}
        );

        m_editButton = makeButton("Edit", [this](Button* sender) {
            this->setExpanded(true, sender);
        });
        m_editButton->setID("ffmpeg-options-edit-button");
        this->getButtonMenu()->addChildAtPosition(m_editButton, Anchor::Center);

        m_collapseButton = makeButton("Collapse", [this](Button* sender) {
            this->setExpanded(false, sender);
        });
        m_collapseButton->setID("ffmpeg-options-collapse-button");
        this->getButtonMenu()->addChildAtPosition(m_collapseButton, Anchor::Center);

        // Keep the title and toggle controls on a header row at the top, so the
        // multiline editor can grow underneath without moving them.
        this->getNameMenu()->updateAnchoredPosition(Anchor::TopLeft, {10.f, -15.f});
        this->getButtonMenu()->updateAnchoredPosition(Anchor::TopRight, {-10.f, -15.f});
        this->getStatusLabel()->updateAnchoredPosition(Anchor::BottomLeft, {12.f, 7.f});

        this->applyExpandedState();
        this->updateState(nullptr);
        return true;
    }

    void updateState(cocos2d::CCNode* invoker) override {
        SettingValueNodeV3::updateState(invoker);

        if (invoker != m_input) {
            m_input->setString(this->getValue());
        }

        this->applyExpandedState();

        bool enabled = this->getSetting()->shouldEnable();
        m_input->setEnabled(enabled);
        m_editButton->setEnabled(enabled);
        m_collapseButton->setEnabled(enabled);

        auto error = validationError(this->getValue());
        if (m_expanded && !error.empty()) {
            this->getStatusLabel()->setText(error);
            this->getStatusLabel()->setColor(cocos2d::ccc3(235, 35, 52));
            this->getStatusLabel()->setVisible(true);
        }
    }

public:
    static FfmpegOptionsSettingNodeV3* create(
        std::shared_ptr<FfmpegOptionsSettingV3> setting,
        float width
    ) {
        auto* ret = new FfmpegOptionsSettingNodeV3();
        if (ret->init(std::move(setting), width)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

} // namespace

Result<std::shared_ptr<SettingV3>> FfmpegOptionsSettingV3::parse(
    std::string key,
    std::string modID,
    matjson::Value const& json
) {
    auto ret = std::make_shared<FfmpegOptionsSettingV3>();
    auto root = checkJson(json, "FfmpegOptionsSettingV3");
    ret->parseBaseProperties(key, modID, root);
    root.checkUnknownKeys();
    return root.ok(std::static_pointer_cast<SettingV3>(ret));
}

SettingNodeV3* FfmpegOptionsSettingV3::createNode(float width) {
    return FfmpegOptionsSettingNodeV3::create(
        std::static_pointer_cast<FfmpegOptionsSettingV3>(shared_from_this()),
        width
    );
}

} // namespace chroma_recorder
