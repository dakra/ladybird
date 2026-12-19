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
#include <LibWebCommon/HTML/CrossProcessId.h>

namespace WebContent::PageOutline {

// An element as its line in an outline begins: with its role, its name and its ref, which it gets if it has none
// (PageElements::ref_of()). A long name is cut.
String name_of(Web::Page&, Web::DOM::Element&, u64 first_new_ref);

// An outline of the page's top-level document for the UI process, as the zweipunkt protocol describes it: a line for
// each element and each piece of text that the accessibility tree has, and for each element a ref
// (PageElements::ref_of()).
// With a selector or a ref it is that of the element they find (PageElements::find()), with what is in it, and with a
// frame that of the document of that navigable, which this process hosts. The document of a frame in this process is
// below the line of the frame.
// The answer is "outline", with `text`, `next_ref`, the least ref that the page would give next, for the outline of the
// page `covered_by`, the name_of() PageElements::cover_of_page() when there is one, and `frames`: for each
// frame in the outline that another process hosts its `navigable` (PageHints::name_of_navigable), the `line` of the
// text that is the frame's, counted from 0, and the `depth` of the lines that go below that one. Or it is what is in
// the way, as PageElements::find() tells it.
JsonValue outline(Web::Page&, Optional<Utf16String> const& selector, Optional<u64> ref, Optional<Web::HTML::CrossProcessId> frame, ReadonlySpan<Web::HTML::CrossProcessId> hidden_frames, u64 first_new_ref);

}
