/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/JsonObject.h>
#include <AK/NeverDestroyed.h>
#include <LibWeb/ARIA/Roles.h>
#include <LibWeb/CSS/ComputedValues.h>
#include <LibWeb/DOM/Document.h>
#include <LibWeb/DOM/Element.h>
#include <LibWeb/DOM/NodeList.h>
#include <LibWeb/DOM/RustFFI.h>
#include <LibWeb/DOM/ShadowRoot.h>
#include <LibWeb/DOM/Text.h>
#include <LibWeb/HTML/AttributeNames.h>
#include <LibWeb/HTML/EventLoop/EventLoop.h>
#include <LibWeb/HTML/HTMLDialogElement.h>
#include <LibWeb/HTML/HTMLInputElement.h>
#include <LibWeb/HTML/HTMLSelectElement.h>
#include <LibWeb/HTML/HTMLTextAreaElement.h>
#include <LibWeb/HTML/LocalNavigable.h>
#include <LibWeb/HTML/NavigableContainer.h>
#include <LibWeb/HTML/Numbers.h>
#include <LibWeb/HTML/Window.h>
#include <LibWeb/Page/EventHandler.h>
#include <LibWeb/Page/GuardedClick.h>
#include <LibWeb/Page/Page.h>
#include <LibWebCommon/Page/Screenshot.h>
#include <WebContent/PageElements.h>
#include <WebContent/PageHints.h>
#include <WebContent/PageOutline.h>

namespace WebContent::PageElements {

static JsonObject answer(StringView status)
{
    JsonObject answer;
    answer.set("status"sv, status);
    return answer;
}

// The frame that the document of an element is in, when that is one of this process.
static GC::Ptr<Web::HTML::NavigableContainer> frame_around(Web::DOM::Element const& element)
{
    auto navigable = element.document().navigable();
    return navigable ? navigable->container() : nullptr;
}

// An element shows when it has a box that is not empty, or something in it has that it does not clip, and is not hidden
// by `visibility` (PageHints::client_rects_of()). One in a frame shows when the frame does too.
static bool shows(Web::DOM::Element& element)
{
    for (GC::Ptr<Web::DOM::Element> shown = element; shown; shown = frame_around(*shown)) {
        if (!any_of(PageHints::client_rects_of(*shown), [](auto const& rect) { return !rect.is_empty(); }))
            return false;
    }
    return true;
}

static bool is_read_only_text_field(Web::DOM::Element const& element)
{
    if (is<Web::HTML::HTMLTextAreaElement>(element))
        return true;
    auto const* input = as_if<Web::HTML::HTMLInputElement>(element);
    return input && input->has_selectable_text();
}

// As a user does who chooses the element.
static void focus(Web::DOM::Element& element)
{
    Web::HTML::Window::run_activation_notification_steps(element.document());
    Web::DOM::RustFFI::rust_html_run_focusing_steps(&element, nullptr, Web::DOM::RustFFI::FocusTrigger::Other, Web::DOM::RustFFI::ScrollIntoViewOnFocus::Yes, Web::DOM::RustFFI::RequestedFocusVisibility::Unspecified);
}

// Whether the element is where what the user types goes.
static bool has_focus(Web::Page& page, Web::DOM::Element const& element)
{
    auto const& document = element.document();
    auto navigable = document.navigable();
    return document.focused_area().ptr() == &element && navigable && page.focused_navigable().ptr() == navigable.ptr();
}

// Whether the value of an input is one that a user picks and does not type: a date or a time, a colour, a place on a
// slider.
static bool has_a_picked_value(Web::HTML::HTMLInputElement const& input)
{
    using Type = Web::HTML::HTMLInputElement::TypeAttributeState;
    return input.has_date_picker() || first_is_one_of(input.type_state(), Type::Color, Type::Range);
}

// Gives such an input the value that the text is, as a user does who picks it.
static JsonValue pick(Web::HTML::HTMLInputElement& input, Utf16String const& text)
{
    using Type = Web::HTML::HTMLInputElement::TypeAttributeState;
    if (!input.is_mutable())
        return answer("read_only"sv);
    focus(input);
    if (input.type_state() == Type::Color) {
        // NB: A colour that is picked for an input has no alpha.
        auto color = Gfx::Color::from_string(text.to_utf8());
        if (!color.has_value() || color->alpha() != 255)
            return answer("not_taken"sv);
        input.did_pick_color(color, Web::HTML::ColorPickerUpdateState::Closed);
    } else if (input.type_state() == Type::Range) {
        auto number = text.to_number<double>();
        if (!number.has_value() || !isfinite(*number))
            return answer("not_taken"sv);
        input.set_slider_value_from_user(*number, Web::HTML::HTMLInputElement::CommitChange::Yes);
    } else {
        input.did_pick_date(text);
        // NB: A text that is no value of an input for a date or a time leaves it without one.
        if (input.value().is_empty() && !text.is_empty())
            return answer("not_taken"sv);
    }
    return answer("done"sv);
}

enum class TypedByKeys : u8 {
    No,
    Yes,
};

static JsonValue fill(Web::Page& page, Web::DOM::Element& element, Utf16String const& text, TypedByKeys typed_by_keys)
{
    if (auto* select = as_if<Web::HTML::HTMLSelectElement>(element)) {
        focus(element);
        if (!Web::DOM::RustFFI::rust_html_select_choose_option_named(select, text.raw_identity()))
            return answer("no_option"sv);
        return answer("done"sv);
    }
    if (auto* input = as_if<Web::HTML::HTMLInputElement>(element); input && has_a_picked_value(*input))
        return pick(*input, text);
    if (!PageHints::is_text_field(element))
        return answer(is_read_only_text_field(element) ? "read_only"sv : "not_fillable"sv);

    focus(element);
    if (!has_focus(page, element))
        return answer("unfocused"sv);
    // NB: A page can make an input for a date of a text field that gets the focus, to show a placeholder until then.
    if (auto* input = as_if<Web::HTML::HTMLInputElement>(element); input && has_a_picked_value(*input))
        return pick(*input, text);
    auto& navigable = *element.document().navigable();
    navigable.select_all();
    // NB: The UI process sends the keys that type the text, of which the first takes the place of what is selected.
    if (typed_by_keys == TypedByKeys::Yes)
        return answer("selected"sv);
    navigable.event_handler().insert_typed_text(text);
    page.client().page_did_change_input_method_context();
    return answer("done"sv);
}

// The refs that the outlines of a page gave the elements of the documents that this process hosts for it.
struct Refs {
    HashMap<i64, u64> of_elements;
    HashMap<u64, i64> elements;
    // The least ref that the page has yet to give.
    u64 next { 1 };
    // With this many, the refs of the elements that are gone are dropped.
    size_t sweep_at { refs_before_first_sweep };

    static constexpr size_t refs_before_first_sweep = 100'000;
};

static HashMap<Web::PageId, Refs>& refs_of_pages()
{
    static NeverDestroyed<HashMap<Web::PageId, Refs>> refs;
    return *refs;
}

// NB: The refs of a document that the page no longer shows name nothing.
static GC::Ptr<Web::DOM::Element> element_with_id(Web::Page& page, i64 id)
{
    auto* element = as_if<Web::DOM::Element>(Web::DOM::Node::from_unique_id(Web::UniqueNodeID { id }));
    if (!element || !element->is_connected() || !element->document().is_fully_active() || &element->document().page() != &page)
        return nullptr;
    return element;
}

Optional<StringView> what_holds_up(Web::Page& page)
{
    // A script that waits does not have the page change under it.
    if (page.has_pending_dialog())
        return "dialog"sv;
    if (Web::HTML::main_thread_event_loop().execution_paused())
        return "paused"sv;
    return {};
}

GC::Ptr<Web::DOM::Document> document_of(Web::Page& page, StringView& obstacle)
{
    if (auto held_up_by = what_holds_up(page); held_up_by.has_value())
        obstacle = *held_up_by;
    else if (auto document = page.has_local_traversable() ? page.local_traversable()->active_document() : nullptr)
        return document;
    else
        obstacle = "missing"sv;
    return nullptr;
}

// Calls the callback with each frame of the document, and of the documents of its frames in this process, that has a
// document, which this process hosts or another one.
static void for_each_frame_of(Web::DOM::Document& document, Function<void(Web::HTML::NavigableContainer&)> const& callback)
{
    Vector<GC::Root<Web::HTML::NavigableContainer>> frames;
    document.for_each_shadow_including_inclusive_descendant([&](Web::DOM::Node& node) {
        auto* container = as_if<Web::HTML::NavigableContainer>(node);
        if (container && container->content_navigable())
            frames.append(GC::make_root(*container));
        return Web::TraversalDecision::Continue;
    });
    for (auto& frame : frames) {
        callback(*frame);
        auto* navigable = as_if<Web::HTML::LocalNavigable>(frame->content_navigable().ptr());
        if (auto frame_document = navigable ? navigable->active_document() : nullptr)
            for_each_frame_of(*frame_document, callback);
    }
}

// Tells the UI process where the frame is, which the process that hosts the frame's document learns from it.
static void place(Web::HTML::NavigableContainer& frame)
{
    // NB: A page that is not shown has no rendering update, which tells where its frames are.
    for (GC::Ptr<Web::DOM::Element> around = frame; around; around = frame_around(*around))
        around->document().update_layout(Web::DOM::UpdateLayoutReason::Debugging);
    Web::Layout::ForcedReadScope read { frame.document() };
    frame.report_content_navigable_viewport_rect(read);
}

// Adds the trees of a document that a selector is looked up in, in the order in which they are searched: the document,
// its shadow trees, and then those of the documents of its frames in this process. What is inside a form control is in
// none of them.
static void add_trees_of(Web::DOM::Document& document, Vector<GC::Root<Web::DOM::ParentNode>>& trees)
{
    trees.append(GC::make_root<Web::DOM::ParentNode>(document));
    Vector<GC::Root<Web::DOM::Document>> documents_of_frames;
    document.for_each_shadow_including_inclusive_descendant([&](Web::DOM::Node& node) {
        if (auto* shadow_root = as_if<Web::DOM::ShadowRoot>(node)) {
            if (shadow_root->is_user_agent_internal())
                return Web::TraversalDecision::SkipChildrenAndContinue;
            trees.append(GC::make_root<Web::DOM::ParentNode>(*shadow_root));
        } else if (auto* container = as_if<Web::HTML::NavigableContainer>(node)) {
            auto* navigable = as_if<Web::HTML::LocalNavigable>(container->content_navigable().ptr());
            if (auto frame_document = navigable ? navigable->active_document() : nullptr)
                documents_of_frames.append(GC::make_root(*frame_document));
        }
        return Web::TraversalDecision::Continue;
    });
    for (auto& frame_document : documents_of_frames)
        add_trees_of(*frame_document, trees);
}

Found find(Web::Page& page, Utf16String const& selector, Optional<u64> ref, ReadonlySpan<Web::HTML::CrossProcessId> hidden_frames)
{
    if (auto held_up_by = what_holds_up(page); held_up_by.has_value())
        return { nullptr, *held_up_by };

    if (ref.has_value()) {
        auto id = refs_of_pages().ensure(page.client().id()).elements.get(*ref);
        auto element = id.has_value() ? element_with_id(page, *id) : nullptr;
        if (!element)
            return { nullptr, "stale"sv };
        auto navigable = element->document().navigable();
        if (!shows(*element) || !navigable || hidden_frames.contains_slow(navigable->local_root()->id()))
            return { nullptr, "hidden"sv };
        return { element };
    }

    // NB: What is in a frame that does not show matches, and does not show.
    Vector<GC::Root<Web::DOM::ParentNode>> trees;
    Optional<size_t> first_hidden_tree;
    auto add_trees_of_roots = [&](bool hidden) {
        for (auto& root : PageHints::local_roots(page)) {
            auto document = root->active_document();
            if (document && hidden_frames.contains_slow(root->id()) == hidden)
                add_trees_of(*document, trees);
        }
    };
    add_trees_of_roots(false);
    first_hidden_tree = trees.size();
    add_trees_of_roots(true);

    auto has_a_match = false;
    for (size_t place = 0; place < trees.size(); ++place) {
        auto matches = trees[place]->query_selector_all(selector);
        if (matches.is_error())
            return { nullptr, "bad_selector"sv };
        has_a_match |= matches.value()->length() != 0;
        for (u32 index = 0; place < *first_hidden_tree && index < matches.value()->length(); ++index) {
            auto* match = as_if<Web::DOM::Element>(const_cast<Web::DOM::Node&>(*matches.value()->item(index)));
            if (match && shows(*match))
                return { match };
        }
    }
    return { nullptr, has_a_match ? "hidden"sv : "missing"sv };
}

u64 next_ref(Web::Page& page, u64 first_new_ref)
{
    return max(refs_of_pages().ensure(page.client().id()).next, first_new_ref);
}

u64 ref_of(Web::Page& page, Web::DOM::Element const& element, u64 first_new_ref)
{
    auto& refs = refs_of_pages().ensure(page.client().id());
    auto id = element.unique_id().value();
    if (auto ref = refs.of_elements.get(id); ref.has_value())
        return *ref;

    if (refs.of_elements.size() >= refs.sweep_at) {
        refs.of_elements.remove_all_matching([&](auto other, auto ref) {
            if (element_with_id(page, other))
                return false;
            refs.elements.remove(ref);
            return true;
        });
        refs.sweep_at = max(Refs::refs_before_first_sweep, refs.of_elements.size() * 2);
    }

    refs.next = max(refs.next, first_new_ref);
    auto ref = refs.next++;
    refs.of_elements.set(id, ref);
    refs.elements.set(ref, id);
    return ref;
}

void forget(Web::PageId page_id)
{
    refs_of_pages().remove(page_id);
}

enum class InLocalRoot : u8 {
    No,
    Yes,
};

// Scrolls an element into view in its document, or, for one without a box, the first thing in it that shows. Returns
// whether something shows.
static bool scroll_into_view_in_document(Web::DOM::Element& element)
{
    if (PageHints::has_a_box(element)) {
        Web::DOM::scroll_element_into_view(element, Web::Bindings::ScrollBehavior::Instant, Web::Bindings::ScrollLogicalPosition::Center, Web::Bindings::ScrollLogicalPosition::Center, Web::DOM::ScrollIntoViewMode::IfNeeded);
        return true;
    }
    auto is_done = false;
    PageHints::for_each_flat_tree_child(element, [&](Web::DOM::Node& child) {
        if (is_done)
            return;
        if (auto* child_element = as_if<Web::DOM::Element>(child)) {
            is_done = !PageHints::is_transparent(*child_element) && shows(*child_element) && scroll_into_view_in_document(*child_element);
        } else if (auto* text = as_if<Web::DOM::Text>(child); text && any_of(PageHints::client_rects_of(*text), [](auto const& rect) { return !rect.is_empty(); })) {
            Web::scroll_text_into_view(*text);
            is_done = true;
        }
    });
    return is_done;
}

// Scrolls the element into view, and each frame of this process that it is in: in the documents of the frames, and in
// that of their local root if asked to.
static void scroll_into_view(Web::DOM::Element& element, InLocalRoot in_local_root = InLocalRoot::Yes)
{
    for (GC::Ptr<Web::DOM::Element> scrolled = element; scrolled; scrolled = frame_around(*scrolled)) {
        if (in_local_root == InLocalRoot::No && !frame_around(*scrolled))
            break;
        scroll_into_view_in_document(*scrolled);
    }
}

// What an element is in on the screen: an element of its document, or the frame of that document.
static GC::Ptr<Web::DOM::Element> element_around(Web::DOM::Element& element)
{
    if (auto* above = element.flat_tree_parent_element())
        return above;
    return frame_around(element);
}

static bool is_dialog(Web::DOM::Element const& element)
{
    auto role = element.role_or_default();
    return role == Web::ARIA::Role::dialog || role == Web::ARIA::Role::alertdialog;
}

static GC::Ptr<Web::DOM::Element> modal_dialog_of(Web::DOM::Document const& document)
{
    auto* dialog = const_cast<Web::HTML::HTMLElement*>(Web::HTML::HTMLElement::blocking_modal_dialog(document));
    return dialog && shows(*dialog) ? dialog : nullptr;
}

static bool fills_most_of(Web::CSSPixelRect const& rect, Web::CSSPixelRect const& whole)
{
    return rect.width() * 4 >= whole.width() * 3 && rect.height() * 4 >= whole.height() * 3;
}

// What a node that a mouse event hits is in, up to what a covered element is in too. What does not show or has no box
// is left out, as is what the browser put in an element.
struct AroundHit {
    GC::Ptr<Web::DOM::Element> innermost {};
    GC::Ptr<Web::DOM::Element> outermost {};
    GC::Ptr<Web::DOM::Element> innermost_dialog {};
    // The outermost element, or the frame that fills most of it.
    GC::Ptr<Web::DOM::Element> outermost_or_frame {};
};

static AroundHit around_hit(Web::DOM::Node& hit, Web::DOM::Element const& covered, HashTable<Web::DOM::Element const*> const& around_covered)
{
    AroundHit around;
    GC::Ptr<Web::DOM::Element> frame;
    GC::Ptr<Web::DOM::Element> element = as_if<Web::DOM::Element>(hit);
    if (!element)
        element = hit.flat_tree_parent_element();
    for (; element && !around_covered.contains(element.ptr()); element = element_around(*element)) {
        auto shadow_root = element->containing_shadow_root();
        if ((shadow_root && shadow_root->is_user_agent_internal()) || !PageHints::has_a_box(*element) || !shows(*element))
            continue;
        if (!around.innermost)
            around.innermost = element;
        if (!around.innermost_dialog && is_dialog(*element))
            around.innermost_dialog = element;
        if (auto const* container = as_if<Web::HTML::NavigableContainer>(*element); container && container->content_navigable())
            frame = element;
        around.outermost = element;
    }
    // NB: What is in a covered frame does not cover it.
    if (element.ptr() == &covered)
        return {};
    around.outermost_or_frame = around.outermost;
    if (frame) {
        auto box_of_frame = PageHints::rect_in_local_root(*frame);
        auto box = PageHints::rect_in_local_root(*around.outermost);
        if (box_of_frame.has_value() && box.has_value() && fills_most_of(box_of_frame->rect, box->rect))
            around.outermost_or_frame = frame;
    }
    return around;
}

// What lies over an element, as a user would name what is to be dealt with before the element can be reached, where a
// mouse event hits a node in the element's place.
static GC::Ptr<Web::DOM::Element> cover_over(Web::DOM::Element& covered, Web::DOM::Node& hit)
{
    HashTable<Web::DOM::Element const*> around_covered;
    for (GC::Ptr<Web::DOM::Element> around = covered; around; around = element_around(*around))
        around_covered.set(around.ptr());

    // NB: A mouse event goes through all that a modal dialog blocks.
    for (GC::Ptr<Web::DOM::Element> blocked = covered; blocked; blocked = frame_around(*blocked)) {
        if (auto dialog = modal_dialog_of(blocked->document()); dialog && !around_covered.contains(dialog.ptr()))
            return dialog;
    }

    auto cover = around_hit(hit, covered, around_covered);
    if (cover.innermost_dialog || !cover.outermost)
        return cover.innermost_dialog;

    // A backdrop fills most of the viewport, and is nothing that a user acts on: what a user deals with lies on it, in the
    // same element, or anywhere when the backdrop is empty.
    // NB: Some pages give a backdrop a tabindex of -1.
    auto backdrop = PageHints::rect_in_local_root(*cover.innermost);
    auto tabindex = Web::HTML::parse_integer(cover.innermost->get_attribute(Web::HTML::AttributeNames::tabindex).value_or({}));
    if (!backdrop.has_value() || (tabindex.has_value() ? *tabindex >= 0 : cover.innermost->is_focusable()))
        return cover.outermost_or_frame;
    Web::CSSPixelRect viewport { {}, backdrop->root->viewport_size() };
    auto area = backdrop->rect.intersected(viewport);
    if (!fills_most_of(area, viewport))
        return cover.outermost_or_frame;
    auto is_empty = !cover.innermost->first_element_child();
    GC::Ptr<Web::DOM::Element> on_backdrop;
    for (auto point : PageHints::points_to_try(area)) {
        auto hit_on_backdrop = Web::node_hit_from_local_root(backdrop->root, point);
        auto on_top = hit_on_backdrop ? around_hit(*hit_on_backdrop, covered, around_covered) : AroundHit {};
        if (on_top.innermost_dialog && (is_empty || on_top.outermost == cover.outermost))
            return on_top.innermost_dialog;
        if (!on_backdrop && on_top.outermost && (on_top.outermost->first_element_child() || is<Web::HTML::NavigableContainer>(*on_top.outermost)))
            on_backdrop = on_top.outermost_or_frame;
    }
    return on_backdrop && !cover.outermost->first_element_child() ? on_backdrop : cover.outermost_or_frame;
}

GC::Ptr<Web::DOM::Element> cover_of_page(Web::Page& page)
{
    if (!page.has_local_traversable())
        return nullptr;
    GC::Ref<Web::HTML::LocalNavigable> root = *page.local_traversable();
    auto document = root->active_document();
    if (!document)
        return nullptr;
    if (auto dialog = modal_dialog_of(*document))
        return dialog;

    // The innermost element around a node that is hit which lies over the page.
    auto over_the_page = [&](Web::DOM::Node& hit) -> GC::Ptr<Web::DOM::Element> {
        GC::Ptr<Web::DOM::Element> element = as_if<Web::DOM::Element>(hit);
        if (!element)
            element = hit.flat_tree_parent_element();
        for (; element; element = element_around(*element)) {
            if (&element->document() != document.ptr())
                continue;
            auto style = element->computed_style();
            if (element->rendered_in_top_layer() || (style && style->position() == Web::CSS::Positioning::Fixed))
                return element;
        }
        return nullptr;
    };

    HashTable<Web::DOM::Element const*> covers;
    auto size = root->viewport_size();
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            auto hit = Web::node_hit_from_local_root(root, { size.width() * (2 * column + 1) / 6, size.height() * (2 * row + 1) / 6 });
            auto cover = hit ? over_the_page(*hit) : nullptr;
            if (!cover)
                return nullptr;
            covers.set(cover.ptr());
        }
    }

    // NB: A page can have all that it shows in elements that are fixed to the viewport. What it hides from sight alone,
    //     as a link for a screen reader or a transparent input, does not count as covered.
    auto is_seen_without = [&](Web::DOM::Element& element) {
        auto place = PageHints::rect_in_local_root(element);
        if (!place.has_value() || place->rect.width() < 3 || place->rect.height() < 3 || !element.check_visibility({ .opacity_property = true, .visibility_property = true }))
            return false;
        for (GC::Ptr<Web::DOM::Element> around = element; around; around = element_around(*around)) {
            if (covers.contains(around.ptr()))
                return false;
        }
        return true;
    };
    GC::Ptr<Web::DOM::Element> cover;
    document->for_each_shadow_including_inclusive_descendant([&](Web::DOM::Node& node) {
        auto* element = as_if<Web::DOM::Element>(node);
        if (!element || !element->is_focusable() || !is_seen_without(*element))
            return Web::TraversalDecision::Continue;
        auto hit = PageHints::node_hit_at_middle_of(page, *element);
        auto over = hit ? over_the_page(*hit) : nullptr;
        if (!over || !covers.contains(over.ptr()))
            return Web::TraversalDecision::Continue;
        cover = cover_over(*element, *hit);
        return cover ? Web::TraversalDecision::Break : Web::TraversalDecision::Continue;
    });
    return cover;
}

JsonValue act(Web::Page& page, StringView action, Utf16String const& selector, Optional<u64> ref, Utf16String const& text, Optional<Web::HTML::CrossProcessId> frame, ReadonlySpan<Web::HTML::CrossProcessId> hidden_frames, u64 first_new_ref)
{
    // A key that goes where the focus is needs a page that takes it.
    if (action == "ready"sv) {
        StringView obstacle;
        return answer(document_of(page, obstacle) ? "done"sv : obstacle);
    }
    if (action == "show_frame"sv) {
        auto navigable = frame.has_value() && !what_holds_up(page).has_value() ? page.navigable_with_id(*frame) : nullptr;
        if (auto container = navigable ? navigable->container() : nullptr) {
            scroll_into_view(*container);
            place(*container);
        }
        return answer("done"sv);
    }
    if (action == "place_frames"sv) {
        JsonArray hidden;
        if (!what_holds_up(page).has_value()) {
            for (auto& root : PageHints::local_roots(page)) {
                auto document = root->active_document();
                if (!document)
                    continue;
                for_each_frame_of(*document, [&](Web::HTML::NavigableContainer& container) {
                    if (is<Web::HTML::LocalNavigable>(*container.content_navigable()))
                        return;
                    if (shows(container))
                        place(container);
                    else
                        hidden.must_append(PageHints::name_of_navigable(container.content_navigable()->id()));
                });
            }
        }
        auto placed = answer("done"sv);
        placed.set("hidden"sv, move(hidden));
        return placed;
    }

    auto found = find(page, selector, ref, hidden_frames);
    if (!found.element)
        return answer(found.obstacle);
    auto element = found.element;

    if (action == "wait_for"sv)
        return answer("done"sv);
    if (action == "screenshot"sv) {
        auto found = answer("node"sv);
        found.set("node"sv, element->unique_id().value());
        if (auto navigable = element->document().navigable()) {
            auto root = PageHints::name_of_root(page, navigable->local_root());
            found.set("by_boxes"sv, !navigable->is_local_root() || !root.is_null() || !PageHints::has_a_box(*element));
            found.set("navigable"sv, move(root));
        }
        return found;
    }
    // NB: The pointer can be over an element that is disabled.
    auto is_hover = action == "hover"sv;
    if (!is_hover && element->is_actually_disabled())
        return answer("disabled"sv);
    if (action.is_one_of("fill"sv, "type"sv))
        return fill(page, *element, text, action == "type"sv ? TypedByKeys::Yes : TypedByKeys::No);
    if (action == "press"sv) {
        focus(*element);
        return answer(has_focus(page, *element) ? "done"sv : "unfocused"sv);
    }
    if (action != "click"sv && !is_hover)
        return {};

    auto point = PageHints::hit_point_in_local_root(page, *element);
    if (!point.has_value()) {
        scroll_into_view(*element);
        point = PageHints::hit_point_in_local_root(page, *element);
    }
    if (!point.has_value()) {
        // NB: The frame that the local root is in may be out of the view of the document around it, which another
        //     process hosts, or that process may not have told where the frame is.
        auto covered = answer("covered"sv);
        if (auto navigable = element->document().navigable())
            covered.set("navigable"sv, PageHints::name_of_root(page, navigable->local_root()));
        auto hit = PageHints::node_hit_at_middle_of(page, *element);
        if (auto cover = hit ? cover_over(*element, *hit) : nullptr)
            covered.set("by"sv, PageOutline::name_of(page, *cover, first_new_ref));
        covered.set("next_ref"sv, next_ref(page, first_new_ref));
        return covered;
    }
    auto position = page.css_to_device_point(point->point);
    if (is_hover) {
        // NB: A move that the UI process sends waits for the next rendering update, which a page that is not shown
        //     does not get.
        page.handle_mousemove(point->root, position, position, 0, 0, nullptr);
        return answer("done"sv);
    }
    auto click = answer("click"sv);
    click.set("node"sv, element->unique_id().value());
    click.set("navigable"sv, PageHints::name_of_root(page, point->root));
    click.set("x"sv, position.x().value());
    click.set("y"sv, position.y().value());
    return click;
}

bool take_screenshot(Web::Page& page, Compositing::ScreenshotRequestId request, Web::UniqueNodeID node)
{
    auto element = GC::Ptr { as_if<Web::DOM::Element>(Web::DOM::Node::from_unique_id(node)) };
    if (!element || !element->is_connected() || !element->document().is_fully_active() || &element->document().page() != &page)
        return false;
    // NB: The local root records the whole of its document, and of the document of a frame what the frame shows.
    scroll_into_view(*element, InLocalRoot::No);
    auto found = PageHints::rect_in_local_root(*element);
    if (!found.has_value())
        return false;

    // The Compositor measures the frame from the corner of the root's viewport, and the root fills its canvas by the
    // place in its document.
    auto in_viewport = page.enclosing_device_rect(found->rect).to_type<int>();
    auto scrolled_by = page.enclosing_device_rect(found->root->viewport_rect()).location().to_type<int>();
    Gfx::IntSize size { min(in_viewport.width(), Web::maximum_screenshot_dimension), min(in_viewport.height(), Web::maximum_screenshot_dimension) };
    Web::HTML::PaintConfig paint_config { .canvas_fill_rect = in_viewport.translated(scrolled_by) };
    // NB: The UI process hears from the Compositor whether the screenshot was taken.
    found->root->render_screenshot(request, size, paint_config, [](Web::Compositor::ScreenshotResult) { }, in_viewport.location());
    return true;
}

}
