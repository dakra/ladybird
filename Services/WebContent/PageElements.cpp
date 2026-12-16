/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/JsonObject.h>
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
    auto& document = element.document();
    auto& traversable = *page.local_traversable();
    if (document.focused_area().ptr() != &element || traversable.active_document().ptr() != &document)
        return answer("unfocused"sv);
    traversable.select_all();
    traversable.event_handler().insert_typed_text(text);
    page.client().page_did_change_input_method_context();
    return answer("done"sv);
}

JsonValue act(Web::Page& page, StringView action, Utf16String const& selector, Utf16String const& text)
{
    // A script that waits, in a dialog of this page or another of the process or for a synchronous request, does not
    // have the page change under it.
    if (page.has_pending_dialog())
        return answer("dialog"sv);
    if (Web::HTML::main_thread_event_loop().execution_paused())
        return answer("paused"sv);
    auto document = page.has_local_traversable() ? page.local_traversable()->active_document() : nullptr;
    if (!document)
        return answer("missing"sv);
    auto matches = document->query_selector_all(selector);
    if (matches.is_error())
        return answer("bad_selector"sv);

    GC::Ptr<Web::DOM::Element> element;
    for (u32 index = 0; !element && index < matches.value()->length(); ++index) {
        auto* match = as_if<Web::DOM::Element>(const_cast<Web::DOM::Node&>(*matches.value()->item(index)));
        if (match && shows(*match))
            element = match;
    }
    if (!element)
        return answer(matches.value()->length() == 0 ? "missing"sv : "hidden"sv);

    if (action == "wait_for"sv)
        return answer("done"sv);
    if (action == "screenshot"sv) {
        auto found = answer("node"sv);
        found.set("node"sv, element->unique_id().value());
        return found;
    }
    if (element->is_actually_disabled())
        return answer("disabled"sv);
    if (action == "fill"sv)
        return fill(page, *element, text);
    if (action != "click"sv)
        return {};

    auto point = PageHints::hit_point_in_top_level_viewport(page, *element);
    if (!point.has_value()) {
        Web::DOM::scroll_element_into_view(*element, Web::Bindings::ScrollBehavior::Instant, Web::Bindings::ScrollLogicalPosition::Center, Web::Bindings::ScrollLogicalPosition::Center, Web::DOM::ScrollIntoViewMode::IfNeeded);
        point = PageHints::hit_point_in_top_level_viewport(page, *element);
    }
    if (!point.has_value())
        return answer("covered"sv);
    auto position = page.css_to_device_point(*point);
    auto click = answer("click"sv);
    click.set("node"sv, element->unique_id().value());
    click.set("x"sv, position.x().value());
    click.set("y"sv, position.y().value());
    return click;
}

}
