/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/JsonValue.h>
#include <AK/StringView.h>
#include <AK/Utf16String.h>
#include <LibWeb/Forward.h>

namespace WebContent::PageElements {

// Acts on the first element that the selector finds in the page's top-level document and that shows, for the UI
// process, which asks again while the answer says what is in the way: "missing", "hidden", "disabled", "read_only",
// "covered" or "unfocused". The action is that of a message of the Emacs protocol: "wait_for" and "fill" answer "done",
// "click" answers "click" with the point to click in the device pixels of the viewport and the element as "node", and
// "screenshot" answers "node". An answer of "bad_selector", "not_fillable" or "no_option" is final.
JsonValue act(Web::Page&, StringView action, Utf16String const& selector, Utf16String const& text);

}
