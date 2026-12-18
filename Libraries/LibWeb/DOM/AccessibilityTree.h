/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <LibWeb/DOM/Document.h>
#include <LibWeb/Forward.h>
#include <LibWebCommon/Forward.h>

namespace Web::DOM {

// NB: What the hooks of the accessible name and description computation read, see accessible_name_step() in Node.cpp.
struct AccessibleNameContext {
    Layout::BegunRead const& read;
    GC::Ref<Document const> document;
};

// NB: libweb_rust builds the accessibility tree, see Rust/src/html/accessibility_tree.rs.
Utf16String accessibility_tree_as_json(Document&);
void build_accessibility_node_data(Document&, Vector<WebView::AccessibilityNodeData>&, AccessibilityChangeTracker*);
// The node data of one element, without children, whether or not the tree exposes the element.
WEB_API WebView::AccessibilityNodeData build_accessibility_node_data_of_element(Element&, i64 parent_id = -1);
Document::CachedAccessibleText compute_accessible_text(Element const&, Document const&);

}
