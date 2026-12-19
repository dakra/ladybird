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
#include <LibWebCommon/HTML/CrossProcessId.h>
#include <LibWebCommon/Page/PageId.h>

namespace WebContent::PageElements {

// Why the UI process has to leave the page as it is: a script waits, in a "dialog" of this page or another of the
// process, or "paused" for a synchronous request.
Optional<StringView> what_holds_up(Web::Page&);
// The page's top-level document, unless what_holds_up() tells of something or the document is "missing".
GC::Ptr<Web::DOM::Document> document_of(Web::Page&, StringView& obstacle);

// An element of a document that this process hosts for the page, as the UI process names it: by a selector, or by the
// ref that an outline of the page gave the element (PageOutline). A selector finds the first element that it matches
// and that shows. It is looked up in the document of each local root of the page, then in the shadow trees of that
// document, and then in the same way in the documents of its frames in this process. Nothing shows in a local root
// that is one of the hidden frames: those that do not show in the documents of other processes, as act() tells the UI
// process of them.
struct Found {
    GC::Ptr<Web::DOM::Element> element;
    // Without an element, what is in the way: what what_holds_up() tells, "bad_selector", "hidden" when the element
    // does not show, "missing" when the selector matches nothing, and "stale" when the ref names nothing here.
    StringView obstacle {};
};
Found find(Web::Page&, Utf16String const& selector, Optional<u64> ref, ReadonlySpan<Web::HTML::CrossProcessId> hidden_frames);

// The ref of an element, which it keeps for as long as it is in its document and the page shows that. A new one is the
// least that the page has not given and that is not below first_new_ref: the refs of the documents that a view of the
// UI process has shown, in whichever process, are all different.
u64 ref_of(Web::Page&, Web::DOM::Element const&, u64 first_new_ref);
// The least ref that the page would give next.
u64 next_ref(Web::Page&, u64 first_new_ref);

// What lies over the page's top-level document wherever the viewport shows it, with something that a user acts on
// behind it: a modal dialog, or what is fixed to the viewport, as a consent message with its backdrop. It is the
// element that the "covered" of act() names.
GC::Ptr<Web::DOM::Element> cover_of_page(Web::Page&);

// Acts on the element that find() finds, for the UI process, which asks again while the answer says what is in the way:
// what find() tells, "disabled", "read_only", "covered" or "unfocused". The action is that of a message of the Emacs
// protocol: "wait_for" and "fill" answer "done", and so do "press" once the element has the focus and "hover" once the
// pointer is over it; "type" is a "fill" whose text the UI process types with keys, and answers "selected" once a text
// field has the focus and all of its text is selected, and "done" for what "fill" fills without typing; "click" answers
// "click" with the point to click in the device pixels of the viewport of the local root that the element is in, that
// root as "navigable" (PageHints::name_of_root) and the element as "node", and "screenshot" answers "node" with the
// element, the root, and as "by_boxes" whether the screenshot is one that take_screenshot() takes. A "covered" for a
// click or a hover names the root too, and as "by" what lies over the element, when something does
// (PageOutline::name_of()): the dialog that a user would deal with, or else the outermost element that does not have
// the covered one in it, or the frame that fills it. It has the "next_ref" of an outline. An answer of "bad_selector",
// "not_fillable", "no_option" or "not_taken" is final, and so is "stale" when no process of the page has the ref.
// Three actions are about no element. "ready" answers "done" when nothing holds the page up. "place_frames" is about
// the frames in the documents of this process whose documents other processes host: it tells the UI process where
// each one is that shows, which the process that hosts the frame's document learns from it, and answers "done" with
// the others as "hidden", by their navigables. "show_frame" scrolls the frame of this process that holds the navigable
// into view, with the frames around it, tells where it is, and answers "done".
// The process answers "settled" itself, once the tasks that were queued when it was asked have run.
JsonValue act(Web::Page&, StringView action, Utf16String const& selector, Optional<u64> ref, Utf16String const& text, Optional<Web::HTML::CrossProcessId> frame, ReadonlySpan<Web::HTML::CrossProcessId> hidden_frames, u64 first_new_ref);

// Names the Compositor the frame of the screenshot that the UI process asked it for: where the boxes of the element are
// in the local root that its document is in, once the frames of this process around the element show it. That is for
// an element in another document than the top-level one of the page, and for one that has only the boxes of
// what is in it: Web::Page takes no screenshot of either. False if there is nothing to name.
bool take_screenshot(Web::Page&, Compositing::ScreenshotRequestId, Web::UniqueNodeID);

// Forgets a page that is gone.
void forget(Web::PageId);

}
