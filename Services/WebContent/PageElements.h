/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/JsonValue.h>
#include <AK/Optional.h>
#include <AK/StringView.h>
#include <AK/Utf16String.h>
#include <LibGC/Ptr.h>
#include <LibWeb/Forward.h>
#include <LibWebCommon/Page/PageId.h>

namespace WebContent::PageElements {

// The page's top-level document, unless the UI process has to leave it as it is: a script waits, in a "dialog" of this
// page or another of the process or "paused" for a synchronous request, or the document is "missing".
GC::Ptr<Web::DOM::Document> document_of(Web::Page&, StringView& obstacle);

// An element of the page's top-level document, as the UI process names it: by a selector, which finds the first
// element that it matches and that shows, or by the ref that an outline of the page gave the element (PageOutline).
struct Found {
    GC::Ptr<Web::DOM::Element> element;
    // Without an element, what is in the way: what document_of() tells, "bad_selector", "hidden" when the element
    // does not show, "missing" when the selector matches nothing, and "stale" when the ref names nothing.
    StringView obstacle {};
};
Found find(Web::Page&, Utf16String const& selector, Optional<u64> ref);

// The ref of an element of the page's top-level document, which it keeps for as long as it is in that document. A new
// one is the least that the page has not given and that is not below first_new_ref: the refs of the documents that a
// view of the UI process has shown, in whichever process, are all different.
u64 ref_of(Web::Page&, Web::DOM::Element const&, u64 first_new_ref);
// The least ref that the page would give next.
u64 next_ref(Web::Page&, u64 first_new_ref);

// Acts on the element that find() finds, for the UI process, which asks again while the answer says what is in the way:
// what find() tells, "disabled", "read_only", "covered" or "unfocused". The action is that of a message of the Emacs
// protocol: "wait_for" and "fill" answer "done", and so do "press" once the element has the focus and "hover" once the
// pointer is over it; "click" answers "click" with the point to click in the device pixels of the viewport and the
// element as "node", and "screenshot" answers "node". "ready" is about no element: it answers "done" when nothing
// holds the page up. An answer of "bad_selector", "stale", "not_fillable" or "no_option" is final. The process answers
// "settled" itself, once the tasks that were queued when it was asked have run.
JsonValue act(Web::Page&, StringView action, Utf16String const& selector, Optional<u64> ref, Utf16String const& text);

// Forgets a page that is gone.
void forget(Web::PageId);

}
