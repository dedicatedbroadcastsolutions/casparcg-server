/*
 * Copyright (c) 2011 Sveriges Television AB <info@casparcg.com>
 *
 * This file is part of CasparCG (www.casparcg.com).
 *
 * CasparCG is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * CasparCG is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with CasparCG. If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <boost/algorithm/string.hpp>

#include <algorithm>
#include <cctype>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace caspar { namespace ffmpeg {

// Options in the order given on the command line. Repeats are preserved so that FFmpeg CLI style
// usage such as several `-metadata:a:0 key=value` entries can be applied in full.
using option_list = std::vector<std::pair<std::string, std::string>>;

// Splits an FFmpeg CLI style argument string into options. A token beginning with '-' followed by
// a letter or '_' starts a new option; all tokens up to the next option form its value, so values
// may contain whitespace (e.g. `-metadata:a:0 title=Pair 1`).
inline option_list parse_options(const std::string& args)
{
    option_list              options;
    std::vector<std::string> tokens;
    boost::algorithm::split(tokens, args, boost::algorithm::is_any_of(" \t\r\n"), boost::algorithm::token_compress_on);

    for (auto& token : tokens) {
        if (token.empty()) {
            continue;
        }

        const bool is_name = token.size() > 1 && token[0] == '-' &&
                             (std::isalpha(static_cast<unsigned char>(token[1])) != 0 || token[1] == '_');
        if (is_name) {
            options.emplace_back(token.substr(1), std::string());
        } else if (!options.empty()) {
            auto& value = options.back().second;
            if (!value.empty()) {
                value += ' ';
            }
            value += token;
        }
    }

    return options;
}

// Removes every option whose name ends with `suffix` and returns them with the suffix stripped.
// Stream specifiers nest like in the FFmpeg CLI: `b:a:1` matches suffix ":a:1" but not ":a".
inline option_list take_options(option_list& options, const std::string& suffix)
{
    option_list taken;
    option_list rest;

    for (auto& p : options) {
        if (p.first.size() > suffix.size() && boost::algorithm::ends_with(p.first, suffix)) {
            taken.emplace_back(p.first.substr(0, p.first.size() - suffix.size()), std::move(p.second));
        } else {
            rest.push_back(std::move(p));
        }
    }

    options = std::move(rest);
    return taken;
}

// Removes every option called `name`; the last value given wins, as in the FFmpeg CLI.
inline std::optional<std::string> take_option(option_list& options, const std::string& name)
{
    std::optional<std::string> value;
    option_list                rest;

    for (auto& p : options) {
        if (p.first == name) {
            value = std::move(p.second);
        } else {
            rest.push_back(std::move(p));
        }
    }

    options = std::move(rest);
    return value;
}

inline bool has_option(const option_list& options, const std::string& name)
{
    return std::any_of(options.begin(), options.end(), [&](const auto& p) { return p.first == name; });
}

// Collapses to a map for AVDictionary conversion; later entries override earlier ones.
inline std::map<std::string, std::string> to_option_map(const option_list& options)
{
    std::map<std::string, std::string> map;
    for (auto& p : options) {
        map[p.first] = p.second;
    }
    return map;
}

}} // namespace caspar::ffmpeg
