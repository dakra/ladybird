/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/String.h>
#include <LibWeb/Export.h>
#include <LibWeb/Forward.h>

namespace Web {

// Runs the source, as a classic script of the page's own world, in a task of the document. Calls the callback with the
// JSON of what the script's value settles to as await would settle it, or with the message of what the script, its
// promise or JSON.stringify() threw. With `print` the JSON is that of the text a console prints for the value. Does not
// call it when the document stops being fully active before that, or when the promise never settles.
WEB_API void evaluate_script(DOM::Document&, String const& source, bool print, Function<void(bool threw, String json_or_message)>);

}
