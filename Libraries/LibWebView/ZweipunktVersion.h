/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/String.h>
#include <AK/StringView.h>

namespace WebView {

// The version of the server, whose releases are apart from those of Ladybird and of ladybird.el.
inline constexpr auto ZWEIPUNKT_VERSION = "0.1.0"sv;

// The commit of Ladybird's master branch that this branch is based on, and the day of that commit.
inline constexpr auto ZWEIPUNKT_LADYBIRD_COMMIT = "3056c211b1f"sv;
inline constexpr auto ZWEIPUNKT_LADYBIRD_DATE = "2026-12-19"sv;

// What --version prints and a client reads in the welcome.
inline String zweipunkt_version_string()
{
    return MUST(String::formatted("zweipunkt {} (Ladybird {}, {})", ZWEIPUNKT_VERSION, ZWEIPUNKT_LADYBIRD_COMMIT, ZWEIPUNKT_LADYBIRD_DATE));
}

}
