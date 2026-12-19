/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/JsonValue.h>
#include <AK/String.h>
#include <AK/Vector.h>
#include <LibGC/Ptr.h>
#include <LibGC/Root.h>
#include <LibWeb/Forward.h>
#include <LibWebCommon/Forward.h>
#include <LibWebCommon/HTML/CrossProcessId.h>
#include <LibWebCommon/Page/PageId.h>
#include <LibWebCommon/PixelUnits.h>

namespace WebContent {

// Hints: labels on what the user could click in the documents a page hosts, which the UI process asked for. The labels
// are elements in a user-agent shadow root, and a click on a labelled element is a guarded click (Web::GuardedClick).
namespace PageHints {

// What can be clicked in the documents of each local root of the page, with its boxes in the device pixels of the local
// root's viewport, and whether the page shows each frame another process hosts.
JsonValue collect(Web::Page&);
// Labels the elements the last collection found: an array of [node id, label] pairs.
void draw(Web::Page&, JsonValue const& labels);
// Shows only the labels that start with the prefix, and sets their typed part apart.
void narrow(Web::Page&, StringView prefix);
void clear(Web::Page&);

// Prepares the activation of an element the last collection found. With its label where it was drawn and a point of it
// hit, a text field gets the focus and a caret, and for anything else the answer names the point to click, in the device
// pixels of the local root it names.
JsonValue prepare_activation(Web::Page&, Web::UniqueNodeID);
// Guards the input events of a click (Web::GuardedClick): they must hit the element, or the container of the frame they
// go on to.
void guard_click(Web::Page&, u64 request_id, Optional<Web::UniqueNodeID> element, Optional<Web::HTML::CrossProcessId> frame, Optional<Web::HTML::CrossProcessId> root, Vector<u64> event_ids, Function<void(bool clicked)> on_finish);
void cancel_click(Web::Page&, u64 request_id);

// Calls a function with each node that is in a node in the flat tree, without what the browser put in an element.
void for_each_flat_tree_child(Web::DOM::Node&, Function<void(Web::DOM::Node&)> const&);
// Whether an element has a box of its own that is not empty.
bool has_a_box(Web::DOM::Element const&);
// Whether an element that has a box has an opacity of 0.
bool is_transparent(Web::DOM::Element const&);
// The boxes that an element shows as, in its document's viewport: its own, or, when it has none that is not empty, those
// of what is in it and is not transparent. That is so for an element with `display: contents`, which has no box, and for
// one with nothing in it but what is positioned or floats. One that clips what is in it shows nothing without a box, and
// one whose box `visibility` hides does not show.
Vector<Web::CSSPixelRect> client_rects_of(Web::DOM::Element&);
// The boxes of a text, in its document's viewport: none for the space between two elements.
Vector<Web::CSSPixelRect> client_rects_of(Web::DOM::Text&);
// The local roots of the page in this process. The documents that the process hosts for the page are those of the roots
// and of their frames in this process.
Vector<GC::Root<Web::HTML::LocalNavigable>> local_roots(Web::Page&);
// A point of the element where a mouse event would hit it, in the viewport of the local root that its document is in,
// if the element shows there.
struct PointInRoot {
    Web::CSSPixelPoint point;
    GC::Ref<Web::HTML::LocalNavigable> root;
};
Optional<PointInRoot> hit_point_in_local_root(Web::Page&, Web::DOM::Element&);
// Points of a box to try with a hit test: the middle, then points just inside the corners and the edges, then 25 spread
// over the box.
Vector<Web::CSSPixelPoint, 34> points_to_try(Web::CSSPixelRect const& box);
// What a mouse event would hit in the middle of the first box of the element that shows any of itself.
GC::Ptr<Web::DOM::Node> node_hit_at_middle_of(Web::Page&, Web::DOM::Element&);
// What holds the boxes of the element, in the viewport of the local root that its document is in.
struct RectInRoot {
    Web::CSSPixelRect rect;
    GC::Ref<Web::HTML::LocalNavigable> root;
};
Optional<RectInRoot> rect_in_local_root(Web::DOM::Element&);
// A local root as the UI process names it: null for the page's traversable.
JsonValue name_of_root(Web::Page&, Web::HTML::LocalNavigable&);
// A navigable as the UI process names it.
String name_of_navigable(Web::HTML::CrossProcessId);
// Whether the element takes typed text: a mutable textarea, a mutable input of a type with selectable text, or an
// editing host.
bool is_text_field(Web::DOM::Element const&);
// Forgets a page that is gone.
void forget(Web::PageId);

}

}
