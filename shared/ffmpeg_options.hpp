// Copyright (c) 2026 FonPhone
// This program and the accompanying materials are made available under the
// terms of the Eclipse Public License 2.0 which is available at
// https://www.eclipse.org/legal/epl-2.0/
// SPDX-License-Identifier: EPL-2.0

#pragma once

#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "protocol.hpp"

namespace chroma_recorder::ffmpeg_options {

inline constexpr char const* kDefaultEncodeOptions =
    "-c:v av1_amf -usage transcoding -quality balanced -rc qvbr "
    "-qvbr_quality_level 30 -preanalysis true -g 120 -aq_mode caq "
    "-high_motion_quality_boost_enable 1";

/// Splits a shell-like option string into argv tokens without invoking a shell.
/// Supports single/double quotes and backslash escapes. Whitespace separates
/// tokens. Returns false with a human-readable error on unterminated quoting.
inline bool tokenize(
    std::string_view input, std::vector<std::string>& tokens, std::string& error
) {
    tokens.clear();
    std::string current;
    bool inToken = false;
    char quote = 0;

    for (std::size_t i = 0; i < input.size(); ++i) {
        char c = input[i];
        if (quote) {
            if (c == quote) {
                quote = 0;
                continue;
            }
            if (c == '\\' && quote == '"') {
                if (i + 1 >= input.size()) {
                    error = "trailing backslash inside double quotes";
                    return false;
                }
                current.push_back(input[++i]);
                continue;
            }
            current.push_back(c);
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (inToken) {
                tokens.push_back(current);
                current.clear();
                inToken = false;
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            inToken = true;
            continue;
        }
        if (c == '\\') {
            if (i + 1 >= input.size()) {
                error = "trailing backslash";
                return false;
            }
            current.push_back(input[++i]);
            inToken = true;
            continue;
        }
        current.push_back(c);
        inToken = true;
    }

    if (quote) {
        error = "unterminated quoted string";
        return false;
    }
    if (inToken) tokens.push_back(current);
    return true;
}

/// Validates option names/token pairing against the supplied set of accepted
/// ffmpeg option names (without the leading dash). Every option must have a
/// value, either as the next token or with -name=value. The special -c:v
/// option must select av1_amf and must be present. This intentionally checks
/// names and structure only; value ranges and encoder compatibility are left
/// to ffmpeg at recording start.
inline bool validate(
    std::string_view input, std::set<std::string> const& optionNames,
    std::vector<std::string> const& tokens, std::string& error
) {
    if (input.empty()) {
        error = "encode options are empty";
        return false;
    }
    if (input.size() > protocol::kEncodeOptionsCapacity) {
        error = "encode options exceed " + std::to_string(protocol::kEncodeOptionsCapacity) +
                " bytes";
        return false;
    }
    if (tokens.empty()) {
        error = "encode options are empty";
        return false;
    }

    bool selectedAv1 = false;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        std::string const& token = tokens[i];
        if (token.size() < 2 || token[0] != '-') {
            error = "unexpected token '" + token + "' (expected -option value pairs)";
            return false;
        }
        std::string nameValue = token.substr(1);
        std::string name = nameValue;
        std::string value;
        bool hasInlineValue = false;
        if (auto eq = nameValue.find('='); eq != std::string::npos) {
            name = nameValue.substr(0, eq);
            value = nameValue.substr(eq + 1);
            hasInlineValue = true;
        }
        if (name.empty()) {
            error = "empty option name in token '" + token + "'";
            return false;
        }
        if (!hasInlineValue) {
            if (i + 1 >= tokens.size()) {
                error = "option -" + name + " requires a value";
                return false;
            }
            value = tokens[++i];
        }
        if (value.empty()) {
            error = "option -" + name + " has an empty value";
            return false;
        }
        if (name == "c:v") {
            if (value != "av1_amf") {
                error = "option -c:v only accepts av1_amf, got '" + value + "'";
                return false;
            }
            selectedAv1 = true;
            continue;
        }
        if (optionNames.find(name) == optionNames.end()) {
            error = "unknown ffmpeg option -" + name;
            return false;
        }
    }
    if (!selectedAv1) {
        error = "encode options must include -c:v av1_amf";
        return false;
    }
    return true;
}

} // namespace chroma_recorder::ffmpeg_options
