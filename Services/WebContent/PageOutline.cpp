/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/CharacterTypes.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/StringBuilder.h>
#include <AK/Utf8View.h>
#include <AK/Vector.h>
#include <LibWeb/ARIA/AttributeNames.h>
#include <LibWeb/ARIA/Roles.h>
#include <LibWeb/CSS/ComputedValues.h>
#include <LibWeb/DOM/AccessibilityTree.h>
#include <LibWeb/DOM/Document.h>
#include <LibWeb/DOM/Element.h>
#include <LibWeb/DOM/ShadowRoot.h>
#include <LibWeb/HTML/AttributeNames.h>
#include <LibWeb/HTML/HTMLBRElement.h>
#include <LibWeb/HTML/HTMLCanvasElement.h>
#include <LibWeb/HTML/HTMLInputElement.h>
#include <LibWeb/HTML/HTMLMediaElement.h>
#include <LibWeb/HTML/HTMLSelectElement.h>
#include <LibWeb/HTML/HTMLSlotElement.h>
#include <LibWeb/HTML/HTMLSlotElementInlines.h>
#include <LibWeb/HTML/HTMLTextAreaElement.h>
#include <LibWeb/HTML/HTMLUnknownElement.h>
#include <LibWeb/HTML/LocalNavigable.h>
#include <LibWeb/HTML/NavigableContainer.h>
#include <LibWeb/Page/Page.h>
#include <LibWebCommon/WebView/AccessibilityNodeData.h>
#include <WebContent/PageElements.h>
#include <WebContent/PageHints.h>
#include <WebContent/PageOutline.h>

namespace WebContent::PageOutline {

using NodeData = WebView::AccessibilityNodeData;

// What is in an element: another element, a piece of text, or the end of a line of text.
struct Item {
    enum class Kind : u8 {
        Element,
        Text,
        LineEnd,
    };
    Kind kind { Kind::LineEnd };
    // Where the node is among the nodes of the tree.
    size_t node { 0 };
};

// What the outline makes of a node of the tree.
struct Entry {
    // What the element has in it, which is listed below its line, or in its place when it has no line.
    Vector<Item> items;
    bool has_a_line { false };
    // An element without a line whose items are listed in its place.
    bool is_passed_over { false };
};

// A line of the outline that is below the line of an element.
struct Child {
    Optional<size_t> element;
    String text;
};

static bool is_text(NodeData const& node)
{
    return node.role == "text leaf"sv;
}

static Web::DOM::Element* element_of(NodeData const& node)
{
    return as_if<Web::DOM::Element>(Web::DOM::Node::from_unique_id(Web::UniqueNodeID { node.id }));
}

// Whether the cursor over an element is the one over a link.
static bool has_a_pointer(Web::DOM::Element const& element)
{
    auto style = element.computed_style();
    if (!style)
        return false;
    // NB: The images of a cursor come before its keyword.
    for (auto const& cursor : style->cursor()) {
        if (!cursor.is_cursor_value)
            return static_cast<Web::CSS::CursorPredefined>(cursor.predefined) == Web::CSS::CursorPredefined::Pointer;
    }
    return false;
}

// Whether a page has made an element one that a user acts on.
static bool is_acted_on(Web::DOM::Element const& element)
{
    if (element.is_focusable() || element.has_attribute(Web::HTML::AttributeNames::onclick))
        return true;
    // An element that a script makes one to click has the cursor of a link as a rule. What is in it inherits the
    // cursor, and is not what is clicked. An element without a box is not one that a click finds.
    auto const* above = element.flat_tree_parent_element();
    return !element.has_display_contents() && has_a_pointer(element) && !(above && has_a_pointer(*above));
}

// Whether a generic element is one that a user acts on.
static bool takes_input(NodeData const& node)
{
    if (node.is_editable || node.is_selected || node.checked_state != NodeData::CheckedState::NotApplicable
        || node.expanded_state != NodeData::ExpandedState::NotApplicable || node.pressed_state != NodeData::PressedState::NotApplicable)
        return true;
    auto const* element = element_of(node);
    return element && is_acted_on(*element);
}

// Whether the outline has a line for an element that the tree leaves out for want of a role: what a user looks at or
// fills in, and an element of a tag of the page's own that a user acts on.
static bool is_listed_beside_the_tree(Web::DOM::Element const& element)
{
    auto has_a_tag_of_the_page = is<Web::HTML::HTMLUnknownElement>(element) || element.local_name().view().contains(u'-');
    if (!is<Web::HTML::HTMLCanvasElement>(element) && !is<Web::HTML::HTMLMediaElement>(element) && !is<Web::HTML::HTMLInputElement>(element)
        && !(has_a_tag_of_the_page && is_acted_on(element)))
        return false;
    if (auto style = element.computed_style(); style && style->visibility() != Web::CSS::Visibility::Visible)
        return false;
    return !first_is_one_of(element.role_or_default(), Web::ARIA::Role::none, Web::ARIA::Role::presentation);
}

// Calls a function with each node that the tree takes for what is in a node: those of the flat tree, without what the
// browser put in an element.
template<typename Callback>
static void for_each_flat_tree_child(Web::DOM::Node& node, Callback callback)
{
    if (auto* element = as_if<Web::DOM::Element>(node)) {
        if (auto shadow_root = element->shadow_root(); shadow_root && !shadow_root->is_user_agent_internal()) {
            shadow_root->for_each_child([&](Web::DOM::Node& child) {
                callback(child);
                return IterationDecision::Continue;
            });
            return;
        }
        if (auto* slot = as_if<Web::HTML::HTMLSlotElement>(*element)) {
            Web::HTML::assign_slottables_if_needed(*slot);
            if (auto assigned = Web::HTML::assigned_nodes_internal(*slot); !assigned.is_empty()) {
                for (auto const& assigned_node : assigned)
                    callback(*assigned_node);
                return;
            }
        }
    }
    node.for_each_child([&](Web::DOM::Node& child) {
        callback(child);
        return IterationDecision::Continue;
    });
}

// The nodes of the tree of a document, with a node for each element beside the tree that the outline lists, and for
// the element that the outline is of. Such a node is in the node of what its element is in, where the element is among
// what that has in it, and has in it the nodes of what is in the element. A node comes before what is in it.
static Vector<NodeData> nodes_of(Web::DOM::Document& document, GC::Ptr<Web::DOM::Element> root = nullptr)
{
    document.update_layout(Web::DOM::UpdateLayoutReason::InspectAccessibilityTree);
    auto nodes = document.build_accessibility_node_data();
    auto* top = document.document_element();
    if (!top || nodes.is_empty() || nodes[0].id != static_cast<i64>(top->unique_id().value()))
        return nodes;

    HashMap<i64, size_t> places;
    for (size_t place = 0; place < nodes.size(); ++place)
        places.set(nodes[place].id, place);

    // The elements beside the tree that get a node, each with the id of the node that it is in. By the id of a node:
    // where the added ones in it are, and the ids of all the nodes that are in it, in the order of the page.
    GC::RootVector<GC::Ref<Web::DOM::Element>> elements_to_add;
    Vector<i64> above_of_added;
    HashMap<i64, size_t> places_of_added;
    HashMap<i64, Vector<size_t>> added_in;
    HashMap<i64, Vector<i64>> found_in;
    // The node of the tree that an added node is in, which the tree gave what is in the element.
    HashMap<i64, i64> tree_node_above;

    GC::RootVector<GC::Ref<Web::DOM::Node>> to_visit;
    Vector<i64> above_of;
    auto visit_what_is_in = [&](Web::DOM::Node& node, i64 above) {
        auto first = to_visit.size();
        for_each_flat_tree_child(node, [&](Web::DOM::Node& child) {
            to_visit.append(child);
            above_of.append(above);
        });
        // NB: The first one is visited first.
        to_visit.span().slice(first).reverse();
    };
    visit_what_is_in(*top, nodes[0].id);
    while (!to_visit.is_empty()) {
        auto node = to_visit.take_last();
        auto above = above_of.take_last();
        auto id = static_cast<i64>(node->unique_id().value());
        auto* element = as_if<Web::DOM::Element>(*node);
        auto has_a_node = places.contains(id);
        if (!has_a_node && element) {
            // NB: As the tree does: the roles that the walk works out can leave the layout out of date, and nothing
            //     of an element that is not shown or is hidden from the tree is in it.
            if (document.layout_is_known_stale())
                document.update_layout(Web::DOM::UpdateLayoutReason::InspectAccessibilityTree);
            if ((!element->has_layout_box() && !element->has_display_contents()) || element->get_attribute(Web::ARIA::AttributeNames::aria_hidden) == u"true"sv)
                continue;
            if (is_listed_beside_the_tree(*element) || element == root.ptr()) {
                places_of_added.set(id, elements_to_add.size());
                added_in.ensure(above).append(elements_to_add.size());
                tree_node_above.set(id, tree_node_above.get(above).value_or(above));
                elements_to_add.append(*element);
                above_of_added.append(above);
                has_a_node = true;
            }
        }
        if (has_a_node)
            found_in.ensure(above).append(id);
        // NB: The tree has only the options of a select and their groups.
        if (element && !is<Web::HTML::HTMLSelectElement>(*element))
            visit_what_is_in(*element, has_a_node ? id : above);
    }
    if (elements_to_add.is_empty())
        return nodes;

    Vector<NodeData> added;
    added.ensure_capacity(elements_to_add.size());
    for (size_t index = 0; index < elements_to_add.size(); ++index)
        added.unchecked_append(Web::DOM::build_accessibility_node_data_of_element(*elements_to_add[index], above_of_added[index]));

    auto node_with = [&](i64 id) -> NodeData* {
        if (auto place = places.get(id); place.has_value())
            return &nodes[*place];
        if (auto place = places_of_added.get(id); place.has_value())
            return &added[*place];
        return nullptr;
    };
    // An added node has the added nodes in it, and the nodes that the tree had in the node above for what is in the
    // element.
    for (auto& node : added) {
        auto found = found_in.get(node.id);
        if (!found.has_value())
            continue;
        for (auto id : *found) {
            auto* below = node_with(id);
            if (below->parent_id != node.id && below->parent_id != *tree_node_above.get(node.id))
                continue;
            below->parent_id = node.id;
            node.child_ids.append(id);
        }
    }
    // A node of the tree with added nodes in it has them where the page has their elements.
    // NB: What the walk did not come by stays, behind the rest.
    for (auto const& [id, _] : added_in) {
        auto place = places.get(id);
        if (!place.has_value())
            continue;
        Vector<i64> child_ids;
        HashTable<i64> found;
        for (auto child : *found_in.get(id)) {
            if (node_with(child)->parent_id != id)
                continue;
            child_ids.append(child);
            found.set(child);
        }
        for (auto child : nodes[*place].child_ids) {
            auto const* below = node_with(child);
            if (!found.contains(child) && (!below || below->parent_id == id))
                child_ids.append(child);
        }
        nodes[*place].child_ids = move(child_ids);
    }

    Vector<NodeData> all;
    all.ensure_capacity(nodes.size() + added.size());
    // The added nodes to come, the next one last.
    Vector<size_t> to_add;
    auto add_what_is_in = [&](i64 id) {
        auto in_node = added_in.get(id);
        for (auto index = in_node.has_value() ? in_node->size() : 0; index-- > 0;)
            to_add.append((*in_node)[index]);
    };
    for (auto& node : nodes) {
        add_what_is_in(node.id);
        all.unchecked_append(move(node));
        while (!to_add.is_empty()) {
            auto& next = added[to_add.take_last()];
            add_what_is_in(next.id);
            all.unchecked_append(move(next));
        }
    }
    return all;
}

// An element that is there for what is in it.
static bool only_holds_others(NodeData const& node)
{
    return first_is_one_of(node.role, "paragraph"sv, "list"sv, "listitem"sv, "rowgroup"sv, "row"sv, "cell"sv, "gridcell"sv, "term"sv, "definition"sv);
}

// An element whose name is what is in it.
static bool is_part_of_a_table(NodeData const& node)
{
    return first_is_one_of(node.role, "row"sv, "cell"sv, "gridcell"sv, "columnheader"sv, "rowheader"sv);
}

// Whether what is in the element is in the line of text that the element is in.
static bool is_in_a_line_of_text(NodeData const& node)
{
    return node.display == "contents"sv || node.display.view().starts_with(u"inline"sv);
}

// Text as the outline has it in quotes: a run of whitespace and control characters is one space, there is none at
// either end, and a surrogate without its pair is U+FFFD. So nothing in it ends a line.
static String normalized(StringView text)
{
    StringBuilder builder;
    auto has_space_before = false;
    for (auto code_point : Utf8View { text }) {
        // NB: AK's is_unicode_control() takes the tilde for a control character.
        auto is_space_or_control = code_point <= 0x20 || (code_point >= 0x7f && code_point <= 0xa0) || code_point == 0x2028 || code_point == 0x2029;
        if (is_space_or_control) {
            has_space_before = !builder.is_empty();
            continue;
        }
        if (has_space_before)
            builder.append(' ');
        has_space_before = false;
        builder.append_code_point(is_unicode_surrogate(code_point) ? 0xfffd : code_point);
    }
    return MUST(builder.to_string());
}

// Whether the name of a tag can be the first word of a line: a page chooses the names of its tags, and the parser
// lets them have a quote, a control character and the word that begins a line of text.
static bool is_a_word_for_an_element(Utf16View const& tag)
{
    if (tag.is_empty() || tag == u"text"sv)
        return false;
    for (size_t index = 0; index < tag.length_in_code_units(); ++index) {
        auto unit = tag.code_unit_at(index);
        if (!is_ascii_lower_alpha(unit) && !is_ascii_digit(unit) && unit != '-')
            return false;
    }
    return true;
}

static String without_spaces(StringView text)
{
    StringBuilder builder;
    for (auto byte : text.bytes()) {
        if (byte != ' ')
            builder.append(static_cast<char>(byte));
    }
    return MUST(builder.to_string());
}

static void append_quoted(StringBuilder& builder, StringView text)
{
    builder.append('"');
    for (auto byte : text.bytes()) {
        if (byte == '"' || byte == '\\')
            builder.append('\\');
        builder.append(static_cast<char>(byte));
    }
    builder.append('"');
}

// Adds a node to what the element above it has in it.
static void append_item(Vector<Item>& items, Vector<Entry>& entries, ReadonlySpan<NodeData> nodes, size_t place)
{
    auto const& node = nodes[place];
    auto& entry = entries[place];
    if (entry.has_a_line) {
        items.append({ Item::Kind::Element, place });
        return;
    }
    // NB: The tree has no node for a line break.
    auto const* dom_node = Web::DOM::Node::from_unique_id(Web::UniqueNodeID { node.id });
    if (dom_node && is<Web::HTML::HTMLBRElement>(dom_node->previous_sibling()))
        items.append({});
    if (is_text(node)) {
        items.append({ Item::Kind::Text, place });
        return;
    }
    auto ends_lines = !entry.is_passed_over || !is_in_a_line_of_text(node);
    if (ends_lines)
        items.append({});
    if (entry.is_passed_over)
        items.extend(move(entry.items));
    if (ends_lines)
        items.append({});
}

// The lines below an element: its elements, and its text, of which the pieces of one line are one piece.
static Vector<Child> children_from(Vector<Item> const& items, ReadonlySpan<NodeData> nodes)
{
    Vector<Child> children;
    StringBuilder line;
    auto end_line = [&] {
        if (auto text = normalized(line.string_view()); !text.is_empty())
            children.append({ {}, move(text) });
        line.clear();
    };
    for (auto const& item : items) {
        if (item.kind == Item::Kind::Text) {
            line.append(nodes[item.node].name);
            continue;
        }
        end_line();
        if (item.kind == Item::Kind::Element)
            children.append({ item.node, {} });
    }
    end_line();
    return children;
}

// Where a link leads, without what the URL has in common with that of the document.
static StringView url_from_document(StringView url, StringView document_url, StringView origin)
{
    if (url.starts_with(document_url) && url.substring_view(document_url.length()).starts_with('#'))
        return url.substring_view(document_url.length());
    if (!origin.is_empty() && url.starts_with(origin) && url.substring_view(origin.length()).starts_with('/'))
        return url.substring_view(origin.length());
    return url;
}

static void append_states(StringBuilder& builder, NodeData const& node)
{
    auto is_mixed = node.checked_state == NodeData::CheckedState::Mixed || node.pressed_state == NodeData::PressedState::Mixed;
    auto append_if = [&](bool holds, StringView state) {
        if (holds) {
            builder.append(' ');
            builder.append(state);
        }
    };
    append_if(node.checked_state == NodeData::CheckedState::Checked, "checked"sv);
    append_if(is_mixed, "mixed"sv);
    append_if(node.pressed_state == NodeData::PressedState::Pressed, "pressed"sv);
    append_if(node.expanded_state == NodeData::ExpandedState::Expanded, "expanded"sv);
    append_if(node.expanded_state == NodeData::ExpandedState::Collapsed, "collapsed"sv);
    append_if(node.is_selected, "selected"sv);
    append_if(node.is_focused, "focused"sv);
    append_if(node.is_disabled, "disabled"sv);
    append_if(node.is_editable, "editable"sv);
    append_if(node.is_read_only, "readonly"sv);
    append_if(node.is_required, "required"sv);
    append_if(node.is_invalid, "invalid"sv);
}

// Adds what the line of an element begins with, up to its ref.
static void append_head(StringBuilder& builder, Web::Page& page, NodeData const& node, Web::DOM::Element* element, StringView name, u64 first_new_ref)
{
    if (!node.role.is_empty())
        builder.append(node.role.view());
    else if (auto const* input = as_if<Web::HTML::HTMLInputElement>(element))
        builder.append(input->type().view());
    else if (element && is_a_word_for_an_element(element->lowercased_local_name().view()))
        builder.append(element->lowercased_local_name().view());
    else
        builder.append("element"sv);
    if (!name.is_empty()) {
        builder.append(' ');
        append_quoted(builder, name);
    }
    if (element)
        builder.appendff(" ref=e{}", PageElements::ref_of(page, *element, first_new_ref));
}

static String placeholder_of(Web::DOM::Element const& element)
{
    if (!is<Web::HTML::HTMLInputElement>(element) && !is<Web::HTML::HTMLTextAreaElement>(element))
        return {};
    auto placeholder = element.get_attribute(Web::HTML::AttributeNames::placeholder);
    return placeholder.has_value() ? normalized(placeholder->to_utf8()) : String {};
}

String name_of(Web::Page& page, Web::DOM::Element& element, u64 first_new_ref)
{
    static constexpr size_t maximum_code_points = 100;

    element.document().update_layout(Web::DOM::UpdateLayoutReason::InspectAccessibilityTree);
    auto node = Web::DOM::build_accessibility_node_data_of_element(element);
    auto name = normalized(node.name);
    if (name.is_empty() && !element.first_element_child())
        name = normalized(element.text_content().value_or({}).to_utf8());
    if (name.is_empty())
        name = placeholder_of(element);
    if (auto code_points = name.code_points(); code_points.length() > maximum_code_points)
        name = MUST(String::formatted("{}…", code_points.unicode_substring_view(0, maximum_code_points).as_string()));

    StringBuilder builder;
    append_head(builder, page, node, &element, name, first_new_ref);
    return MUST(builder.to_string());
}

JsonValue outline(Web::Page& page, Optional<Utf16String> const& selector, Optional<u64> ref, Optional<Web::HTML::CrossProcessId> frame, ReadonlySpan<Web::HTML::CrossProcessId> hidden_frames, u64 first_new_ref)
{
    auto answer = [](StringView status) {
        JsonObject answer;
        answer.set("status"sv, status);
        return answer;
    };

    GC::Ptr<Web::DOM::Document> document;
    GC::Ptr<Web::DOM::Element> root;
    if (frame.has_value()) {
        if (auto held_up_by = PageElements::what_holds_up(page); held_up_by.has_value())
            return answer(*held_up_by);
        auto* navigable = as_if<Web::HTML::LocalNavigable>(page.navigable_with_id(*frame).ptr());
        document = navigable ? navigable->active_document() : nullptr;
        if (!document)
            return answer("missing"sv);
    } else if (selector.has_value() || ref.has_value()) {
        auto found = PageElements::find(page, selector.value_or({}), ref, hidden_frames);
        if (!found.element)
            return answer(found.obstacle);
        root = found.element;
        document = root->document();
    } else {
        StringView obstacle;
        document = PageElements::document_of(page, obstacle);
        if (!document)
            return answer(obstacle);
    }

    auto nodes = nodes_of(*document, root);
    // A link of the page's own document is told without what its URL has in common with the document's.
    auto is_document_of_page = page.has_local_traversable() && page.local_traversable()->active_document().ptr() == document.ptr();
    auto nodes_of_page = is_document_of_page ? nodes.size() : 0;

    // The document of a frame in this process is below the node of the frame. A frame that another process hosts is
    // one line, and the UI process asks that process for what is below it.
    HashTable<size_t> frames;
    HashMap<size_t, Web::HTML::CrossProcessId> frames_of_other_processes;
    for (size_t place = 0; place < nodes.size(); ++place) {
        auto* container = as_if<Web::HTML::NavigableContainer>(element_of(nodes[place]));
        auto content = container ? container->content_navigable() : nullptr;
        if (!content)
            continue;
        frames.set(place);
        auto* local = as_if<Web::HTML::LocalNavigable>(*content);
        if (!local) {
            frames_of_other_processes.set(place, content->id());
            continue;
        }
        auto frame_document = local->active_document();
        if (!frame_document)
            continue;
        auto nodes_of_frame = nodes_of(*frame_document);
        if (nodes_of_frame.is_empty())
            continue;
        nodes_of_frame[0].parent_id = nodes[place].id;
        nodes[place].child_ids.append(nodes_of_frame[0].id);
        nodes.extend(move(nodes_of_frame));
    }

    HashMap<i64, size_t> places;
    for (size_t place = 0; place < nodes.size(); ++place)
        places.set(nodes[place].id, place);

    // The nodes that the outline begins with: the tree's, or the element's. Where the element has no node, as one that
    // the tree hides, they are those of what is in the element.
    Vector<size_t> tops;
    // The element that the outline is of has a line, also where the outline of the page passes over it.
    Optional<size_t> place_of_root;
    if (!root) {
        tops.append(0);
    } else if (auto place = places.get(root->unique_id().value()); place.has_value()) {
        tops.append(*place);
        place_of_root = *place;
    } else {
        Vector<bool> is_in_root;
        is_in_root.resize(nodes.size());
        for (size_t place = 0; place < nodes.size(); ++place) {
            auto const* node = Web::DOM::Node::from_unique_id(Web::UniqueNodeID { nodes[place].id });
            is_in_root[place] = node && root->is_shadow_including_inclusive_ancestor_of(*node);
            auto above = places.get(nodes[place].parent_id);
            if (is_in_root[place] && !(above.has_value() && is_in_root[*above]))
                tops.append(place);
        }
    }
    HashTable<size_t> top_places;
    for (auto top : tops)
        top_places.set(top);

    // NB: A node comes before what is in it, and a tree can be too deep to follow it down by recursion.
    Vector<Entry> entries;
    entries.resize(nodes.size());
    for (auto place = nodes.size(); place-- > 0;) {
        auto const& node = nodes[place];
        if (is_text(node))
            continue;
        auto& entry = entries[place];
        for (auto id : node.child_ids) {
            if (auto below = places.get(id); below.has_value() && *below > place && !top_places.contains(*below))
                append_item(entry.items, entries, nodes, *below);
        }
        auto is_frame = frames.contains(place);
        auto is_root = place_of_root.has_value() && *place_of_root == place;
        entry.is_passed_over = !is_frame && !is_root && (node.role == "document"sv || (node.role == "generic"sv && node.name.is_empty() && !takes_input(node)));
        auto has_something = !node.name.is_empty() || any_of(entry.items, [&](auto const& item) {
            return item.kind == Item::Kind::Element || (item.kind == Item::Kind::Text && !normalized(nodes[item.node].name).is_empty());
        });
        entry.has_a_line = !entry.is_passed_over && (is_frame || is_root || has_something || !only_holds_others(node));
    }
    Vector<Item> top_items;
    for (auto top : tops)
        append_item(top_items, entries, nodes, top);

    auto document_url = document->url().serialize(URL::ExcludeFragment::Yes);
    auto origin = document->origin().is_opaque() ? String {} : document->origin().serialize();

    struct Line {
        Child child;
        size_t depth { 0 };
    };
    // The lines to come, the next one last.
    Vector<Line> lines;
    auto add_lines = [&](Vector<Child> children, size_t depth) {
        for (auto place = children.size(); place-- > 0;)
            lines.append({ move(children[place]), depth });
    };
    add_lines(children_from(top_items, nodes), 0);

    StringBuilder builder;
    JsonArray frames_to_ask_for;
    size_t line_count = 0;
    while (!lines.is_empty()) {
        auto line = lines.take_last();
        if (!builder.is_empty())
            builder.append('\n');
        ++line_count;
        builder.append_repeated(' ', line.depth * 2);
        if (!line.child.element.has_value()) {
            builder.append("text "sv);
            append_quoted(builder, line.child.text);
            continue;
        }

        auto const& node = nodes[*line.child.element];
        auto* element = element_of(node);
        if (auto navigable = frames_of_other_processes.get(*line.child.element); navigable.has_value()) {
            JsonObject frame_to_ask_for;
            frame_to_ask_for.set("navigable"sv, PageHints::name_of_navigable(*navigable));
            frame_to_ask_for.set("line"sv, static_cast<u64>(line_count - 1));
            frame_to_ask_for.set("depth"sv, static_cast<u64>(line.depth + 1));
            frames_to_ask_for.must_append(move(frame_to_ask_for));
        }
        auto children = children_from(entries[*line.child.element].items, nodes);
        auto has_elements = any_of(children, [](auto const& child) { return child.element.has_value(); });

        auto name = normalized(node.name);
        if (has_elements && is_part_of_a_table(node))
            name = {};
        auto name_is_the_text = name.is_empty() && !has_elements && !children.is_empty();
        if (name_is_the_text) {
            StringBuilder text;
            for (auto const& child : children) {
                if (!text.is_empty())
                    text.append(' ');
                text.append(child.text);
            }
            name = MUST(text.to_string());
        }
        if (name.is_empty() && element)
            name = placeholder_of(*element);

        append_head(builder, page, node, element, name, first_new_ref);
        if (auto level = node.heading_level > 0 ? node.heading_level : node.hierarchical_level; level > 0)
            builder.appendff(" level={}", level);
        if (!node.details->url.is_empty()) {
            // NB: A URL that cannot be parsed is the attribute as the page wrote it.
            auto url = normalized(*line.child.element < nodes_of_page ? url_from_document(node.details->url, document_url, origin) : node.details->url.bytes_as_string_view());
            builder.append(" url="sv);
            append_quoted(builder, url);
        }
        auto value = normalized(node.details->value);
        // NB: The tree has no text for the value of an input without a role, as one for a time or for files.
        if (auto const* input = as_if<Web::HTML::HTMLInputElement>(element); input && value.is_empty() && node.role.is_empty()
            && input->type_state() != Web::HTML::HTMLInputElement::TypeAttributeState::Password)
            value = normalized(input->value().to_utf8());
        if (!value.is_empty()) {
            builder.append(" value="sv);
            append_quoted(builder, value);
        } else if (node.details->value_numeric.has_value()) {
            builder.appendff(" value={}", *node.details->value_numeric);
        }
        append_states(builder, node);

        // NB: The text of an element is in its line where its name or its value has it.
        auto has_value = !node.details->value.is_empty();
        auto name_without_spaces = without_spaces(name);
        children.remove_all_matching([&](auto const& child) {
            if (child.element.has_value())
                return false;
            auto text = without_spaces(child.text);
            return name_is_the_text || has_value || name_without_spaces.contains(text);
        });
        add_lines(move(children), line.depth + 1);
    }

    auto outline = answer("outline"sv);
    outline.set("text"sv, MUST(builder.to_string()));
    outline.set("frames"sv, move(frames_to_ask_for));
    if (!root && !frame.has_value()) {
        if (auto cover = PageElements::cover_of_page(page))
            outline.set("covered_by"sv, name_of(page, *cover, first_new_ref));
    }
    outline.set("next_ref"sv, PageElements::next_ref(page, first_new_ref));
    return outline;
}

}
