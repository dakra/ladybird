/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/JsonValue.h>
#include <AK/Optional.h>
#include <AK/Utf16String.h>
#include <LibWeb/Forward.h>

namespace WebContent::PageOutline {

// An outline of the page's top-level document for the UI process, as the Emacs protocol describes it: a line for each
// element and each piece of text that the accessibility tree has, and for each element a ref (PageElements::ref_of()).
// With a selector or a ref it is that of the element they find (PageElements::find()), with what is in it.
// The answer is "outline", with `text`, which begins `offset` bytes into the outline and has at most `limit` bytes of
// it, `total`, how many bytes the outline has, `next`, the offset of what follows `text` when anything does, and
// `next_ref`, the least ref that the page would give next. Or it is what is in the way, as PageElements::find() tells it.
JsonValue outline(Web::Page&, Optional<Utf16String> const& selector, Optional<u64> ref, u64 first_new_ref, u64 offset, u64 limit);

}
