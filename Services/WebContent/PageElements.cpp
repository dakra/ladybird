/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/HashMap.h>
#include <AK/JsonObject.h>
#include <AK/NeverDestroyed.h>
#include <LibWeb/DOM/Document.h>
#include <LibWeb/DOM/Element.h>
#include <LibWeb/DOM/NodeList.h>
#include <LibWeb/DOM/RustFFI.h>
#include <LibWeb/HTML/EventLoop/EventLoop.h>
#include <LibWeb/HTML/HTMLInputElement.h>
#include <LibWeb/HTML/HTMLSelectElement.h>
#include <LibWeb/HTML/HTMLTextAreaElement.h>
#include <LibWeb/HTML/LocalNavigable.h>
#include <LibWeb/HTML/Window.h>
#include <LibWeb/Page/EventHandler.h>
#include <LibWeb/Page/Page.h>
#include <WebContent/PageElements.h>
#include <WebContent/PageHints.h>

namespace WebContent::PageElements {

static JsonObject answer(StringView status)
{
    JsonObject answer;
    answer.set("status"sv, status);
    return answer;
}

// An element shows when it has a box that is not empty, and is not hidden by `visibility`.
static bool shows(Web::DOM::Element& element)
{
    if (!element.check_visibility({ .visibility_property = true }))
        return false;
    return any_of(PageHints::client_rects_of(element), [](auto const& rect) { return !rect.is_empty(); });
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
    return document.focused_area().ptr() == &element && page.local_traversable()->active_document().ptr() == &document;
}

static JsonValue fill(Web::Page& page, Web::DOM::Element& element, Utf16String const& text)
{
    if (auto* select = as_if<Web::HTML::HTMLSelectElement>(element)) {
        focus(element);
        if (!Web::DOM::RustFFI::rust_html_select_choose_option_named(select, text.raw_identity()))
            return answer("no_option"sv);
        return answer("done"sv);
    }
    if (!PageHints::is_text_field(element))
        return answer(is_read_only_text_field(element) ? "read_only"sv : "not_fillable"sv);

    focus(element);
    if (!has_focus(page, element))
        return answer("unfocused"sv);
    auto& traversable = *page.local_traversable();
    traversable.select_all();
    traversable.event_handler().insert_typed_text(text);
    page.client().page_did_change_input_method_context();
    return answer("done"sv);
}

// The refs that the outlines of a page gave the elements of its top-level document.
struct Refs {
    // The document whose elements have them.
    i64 document { 0 };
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
static Refs& refs_of(Web::Page& page, Web::DOM::Document const& document)
{
    auto& refs = refs_of_pages().ensure(page.client().id());
    if (auto id = document.unique_id().value(); refs.document != id) {
        refs.document = id;
        refs.of_elements.clear();
        refs.elements.clear();
        refs.sweep_at = Refs::refs_before_first_sweep;
    }
    return refs;
}

static GC::Ptr<Web::DOM::Element> element_with_id(Web::DOM::Document const& document, i64 id)
{
    auto* element = as_if<Web::DOM::Element>(Web::DOM::Node::from_unique_id(Web::UniqueNodeID { id }));
    if (!element || !element->is_connected() || &element->document() != &document)
        return nullptr;
    return element;
}

GC::Ptr<Web::DOM::Document> document_of(Web::Page& page, StringView& obstacle)
{
    // A script that waits does not have the page change under it.
    if (page.has_pending_dialog())
        obstacle = "dialog"sv;
    else if (Web::HTML::main_thread_event_loop().execution_paused())
        obstacle = "paused"sv;
    else if (auto document = page.has_local_traversable() ? page.local_traversable()->active_document() : nullptr)
        return document;
    else
        obstacle = "missing"sv;
    return nullptr;
}

Found find(Web::Page& page, Utf16String const& selector, Optional<u64> ref)
{
    StringView obstacle;
    auto document = document_of(page, obstacle);
    if (!document)
        return { nullptr, obstacle };

    if (ref.has_value()) {
        auto id = refs_of(page, *document).elements.get(*ref);
        auto element = id.has_value() ? element_with_id(*document, *id) : nullptr;
        if (!element)
            return { nullptr, "stale"sv };
        if (!shows(*element))
            return { nullptr, "hidden"sv };
        return { element };
    }

    auto matches = document->query_selector_all(selector);
    if (matches.is_error())
        return { nullptr, "bad_selector"sv };
    for (u32 index = 0; index < matches.value()->length(); ++index) {
        auto* match = as_if<Web::DOM::Element>(const_cast<Web::DOM::Node&>(*matches.value()->item(index)));
        if (match && shows(*match))
            return { match };
    }
    return { nullptr, matches.value()->length() == 0 ? "missing"sv : "hidden"sv };
}

u64 next_ref(Web::Page& page, u64 first_new_ref)
{
    auto& refs = refs_of_pages().ensure(page.client().id());
    refs.next = max(refs.next, first_new_ref);
    return refs.next;
}

u64 ref_of(Web::Page& page, Web::DOM::Element const& element, u64 first_new_ref)
{
    auto const& document = element.document();
    auto& refs = refs_of(page, document);
    auto id = element.unique_id().value();
    if (auto ref = refs.of_elements.get(id); ref.has_value())
        return *ref;

    if (refs.of_elements.size() >= refs.sweep_at) {
        refs.of_elements.remove_all_matching([&](auto other, auto ref) {
            if (element_with_id(document, other))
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

JsonValue act(Web::Page& page, StringView action, Utf16String const& selector, Optional<u64> ref, Utf16String const& text)
{
    // A key that goes where the focus is needs a page that takes it.
    if (action == "ready"sv) {
        StringView obstacle;
        return answer(document_of(page, obstacle) ? "done"sv : obstacle);
    }

    auto found = find(page, selector, ref);
    if (!found.element)
        return answer(found.obstacle);
    auto element = found.element;

    if (action == "wait_for"sv)
        return answer("done"sv);
    if (action == "screenshot"sv) {
        auto found = answer("node"sv);
        found.set("node"sv, element->unique_id().value());
        return found;
    }
    // NB: The pointer can be over an element that is disabled.
    auto is_hover = action == "hover"sv;
    if (!is_hover && element->is_actually_disabled())
        return answer("disabled"sv);
    if (action == "fill"sv)
        return fill(page, *element, text);
    if (action == "press"sv) {
        focus(*element);
        return answer(has_focus(page, *element) ? "done"sv : "unfocused"sv);
    }
    if (action != "click"sv && !is_hover)
        return {};

    auto point = PageHints::hit_point_in_top_level_viewport(page, *element);
    if (!point.has_value()) {
        Web::DOM::scroll_element_into_view(*element, Web::Bindings::ScrollBehavior::Instant, Web::Bindings::ScrollLogicalPosition::Center, Web::Bindings::ScrollLogicalPosition::Center, Web::DOM::ScrollIntoViewMode::IfNeeded);
        point = PageHints::hit_point_in_top_level_viewport(page, *element);
    }
    if (!point.has_value())
        return answer("covered"sv);
    auto position = page.css_to_device_point(*point);
    if (is_hover) {
        // NB: A move that the UI process sends waits for the next rendering update, which a page that is not shown
        //     does not get.
        page.handle_mousemove(position, position, 0, 0);
        return answer("done"sv);
    }
    auto click = answer("click"sv);
    click.set("node"sv, element->unique_id().value());
    click.set("x"sv, position.x().value());
    click.set("y"sv, position.y().value());
    return click;
}

}
