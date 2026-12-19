/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/AnyOf.h>
#include <AK/Base64.h>
#include <AK/ByteString.h>
#include <AK/Format.h>
#include <AK/JsonArray.h>
#include <AK/JsonValue.h>
#include <AK/QuickSort.h>
#include <AK/ScopeGuard.h>
#include <AK/String.h>
#include <AK/StringBuilder.h>
#include <AK/Time.h>
#include <AK/Utf16String.h>
#include <AK/Utf16View.h>
#include <LibCore/BrowserVersion.h>
#include <LibCore/EventLoop.h>
#include <LibCore/File.h>
#include <LibCore/Timer.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/ImageFormats/PNGWriter.h>
#include <LibGfx/SharedImageBuffer.h>
#include <LibWebCommon/Clipboard/SystemClipboard.h>
#include <LibWebCommon/Page/InputEvent.h>
#include <LibWebCommon/WebView/ConsoleOutput.h>
#include <LibWebView/Application.h>
#include <LibWebView/CanonicalNavigable.h>
#include <LibWebView/CanonicalTraversable.h>
#include <LibWebView/PageBackingStores.h>
#include <LibWebView/URL.h>
#include <LibWebView/Utilities.h>
#include <LibWebView/WebContentPage.h>
#include <LibWebView/ZweipunktProtocol.h>
#include <LibWebView/ZweipunktServer.h>
#include <LibWebView/ZweipunktTransport.h>
#include <LibWebView/ZweipunktWebView.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace WebView {

using Web::UIEvents::KeyCode;
using Web::UIEvents::KeyModifier;
using Web::UIEvents::MouseButton;

// The most pixel bytes one frame record carries. A larger rectangle goes out as bands of rows.
static constexpr size_t maximum_pixel_bytes_per_record = ZweipunktProtocol::maximum_record_length - 1 - ZweipunktProtocol::frame_header_size;
// A smaller rectangle than this is sent as it is, since compressing it saves little.
static constexpr size_t minimum_pixel_bytes_to_compress = 16 * KiB;

using ZweipunktProtocol::maximum_device_pixel_ratio;
using ZweipunktProtocol::maximum_text_bytes;
using ZweipunktProtocol::maximum_viewport_area;
using ZweipunktProtocol::maximum_viewport_dimension;
using ZweipunktProtocol::minimum_device_pixel_ratio;
using ZweipunktProtocol::Viewport;
using ZweipunktProtocol::viewport_from;

static constexpr double maximum_wheel_delta = 1'000'000;
static constexpr int maximum_history_delta = 10'000;

static constexpr size_t maximum_favicon_bytes = 1 * MiB;

// How much of what the consoles of a view's pages output the view keeps, and how many messages an answer has when the
// request names no limit.
static constexpr size_t maximum_kept_console_messages = 1000;
static constexpr size_t maximum_kept_console_bytes = 4 * MiB;
static constexpr size_t maximum_console_url_bytes = 2048;
static constexpr u64 default_console_messages_limit = 100;
// How many requests of a page the view knows at a time, to name the one that fails.
static constexpr size_t maximum_known_page_requests = 1000;
// How much of the requests of a view's pages the view keeps: so many requests, of each so much of its headers either
// way and of either body, and no more than so much in all.
static constexpr size_t maximum_kept_network_requests = 1000;
static constexpr size_t maximum_network_header_bytes = 64 * KiB;
static constexpr size_t maximum_network_body_bytes = 1 * MiB;
static constexpr size_t maximum_kept_network_bytes = 32 * MiB;
static constexpr u64 default_network_requests_limit = 100;
// What a header counts for beside its name and value.
static constexpr size_t bytes_for_a_network_header = 64;
// NB: The requests fit without their headers and bodies, and one of them with them.
static_assert(maximum_kept_network_requests * 3 * maximum_console_url_bytes + 2 * (maximum_network_header_bytes + maximum_network_body_bytes) <= maximum_kept_network_bytes);
// NB: The latest message is always kept.
static_assert(maximum_text_bytes + 2 * maximum_console_url_bytes <= maximum_kept_console_bytes);

static constexpr auto popup_url_timeout = AK::Duration::from_seconds(2);

// A dialog is answered at once by a client that shows it without asking, as Emacs does with an alert. One that is still
// open after this time holds the page up until somebody answers it.
static constexpr auto dialog_answer_grace = AK::Duration::from_milliseconds(300);
static constexpr auto dialog_in_the_way = "a dialog holds the page up; dialog_closed answers it"sv;

// These make text fit for the wire: valid UTF-8, with a replacement character for what is not, of a bounded length.
static String wire_text(StringView text)
{
    return ZweipunktProtocol::wire_text(text);
}

static String wire_text(String const& text)
{
    return wire_text(text.bytes_as_string_view());
}

static String wire_text(ByteString const& text)
{
    return wire_text(text.view());
}

static String wire_text(Utf16View const& text)
{
    // NB: A code unit takes at least one byte of UTF-8.
    auto text_to_convert = text;
    if (text_to_convert.length_in_code_units() > maximum_text_bytes)
        text_to_convert = text_to_convert.substring_view(0, maximum_text_bytes);
    auto converted = String::from_utf16_with_replacement_character(text_to_convert);
    if (converted.is_error())
        return {};
    return wire_text(converted.value().bytes_as_string_view());
}

static String wire_text(Utf16String const& text)
{
    return wire_text(text.utf16_view());
}

static String wire_text(URL::URL const& url)
{
    return wire_text(url.serialize().bytes_as_string_view());
}

template<typename... Parameters>
static String wire_formatted(CheckedFormatString<Parameters...>&& format, Parameters const&... parameters)
{
    StringBuilder builder;
    builder.appendff(move(format), parameters...);
    return wire_text(builder.string_view());
}

static Optional<double> number(JsonObject const& object, StringView key)
{
    auto value = object.get(key);
    if (!value.has_value() || !value->is_number())
        return {};
    return value->get_double_with_precision_loss();
}

static int integer(JsonObject const& object, StringView key, int fallback = 0)
{
    auto value = number(object, key);
    if (!value.has_value() || !isfinite(*value))
        return fallback;
    return static_cast<int>(clamp(round(*value), -2147483647.0, 2147483647.0));
}

// The URL of a page as a console message has it, which is enough to tell the page by.
static String console_url(URL::URL const& url)
{
    return ZweipunktProtocol::wire_text(url.serialize(), maximum_console_url_bytes);
}

static JsonValue string_or_null(Optional<String> const& string)
{
    if (string.has_value())
        return wire_text(*string);
    return JsonValue {};
}

static JsonValue echoed(JsonObject const& object, StringView key)
{
    if (auto value = object.get(key); value.has_value())
        return *value;
    return JsonValue {};
}

// Writes a file that only this user reads. Without a path, the file gets a name in /tmp, where anyone can put a file or
// a link at a name, so that one is a file this process creates.
// Without a path the file is <name><suffix> in ZweipunktTransport::private_directory(), or where there is none or it
// cannot be made there, /tmp/<name>-XXXXXX<suffix> with XXXXXX chosen at random: anyone can put a file or a link at a
// name in /tmp.
static ErrorOr<ByteString> write_private_file(Optional<ByteString> const& path, StringView default_name, StringView suffix, ReadonlyBytes contents)
{
    auto fd = -1;
    auto written_path = path.value_or({});
    if (path.has_value()) {
        fd = ::open(path->characters(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0)
            return Error::from_syscall("open"sv, errno);
    } else {
        if (auto directory = ZweipunktTransport::private_directory(); directory.has_value()) {
            written_path = ByteString::formatted("{}/{}{}", *directory, default_name, suffix);
            (void)::unlink(written_path.characters());
            fd = ::open(written_path.characters(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        }
        if (fd < 0) {
            auto pattern = ByteString::formatted("/tmp/{}-XXXXXX{}", default_name, suffix);
            Vector<char> name;
            name.append(pattern.characters(), pattern.length() + 1);
            fd = ::mkstemps(name.data(), static_cast<int>(suffix.length()));
            if (fd < 0)
                return Error::from_syscall("mkstemps"sv, errno);
            written_path = name.data();
            (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
        }
    }

    auto file = TRY(Core::File::adopt_fd(fd, Core::File::OpenMode::Write));
    TRY(file->write_until_depleted(contents));
    return written_path;
}

NonnullOwnPtr<ZweipunktWebView> ZweipunktWebView::create(Core::AnonymousBuffer theme, Web::DevicePixelSize viewport_size, double device_pixel_ratio, ZweipunktServer& server, u32 id, Optional<CanonicalTraversable&> traversable)
{
    auto view = adopt_own(*new ZweipunktWebView(move(theme), viewport_size, device_pixel_ratio, server, id));
    // NB: update_visibility() says when the page renders.
    MUST(view->initialize_tab(Web::HTML::VisibilityState::Hidden, traversable));
    view->set_presents_from_cpu_memory(true);
    // The view keeps what the consoles of its pages output, for who asks later.
    view->start_sending_console_output(true, true);
    return view;
}

ZweipunktWebView::ZweipunktWebView(Core::AnonymousBuffer theme, Web::DevicePixelSize viewport_size, double device_pixel_ratio, ZweipunktServer& server, u32 id)
    // NB: Nobody is shown the headless view that stands in for a window that the server refuses a view.
    : HeadlessWebView(move(theme), viewport_size, IsPrivate::No, IsShownToAUser::No)
    , m_server(server)
    , m_id(id)
{
    m_device_pixel_ratio = device_pixel_ratio;

    on_title_change = [this](auto const&) { schedule_state(); };
    on_url_change = [this](auto const&) { schedule_state(); };
    on_loading_state_change = [this](bool) { schedule_state(); };
    on_load_start = [this] { ++m_loads_begun; };

    on_load_finish = [this](URL::URL const& url) {
        send_state();
        auto finished = message("load_finished"sv);
        finished.set("url"sv, wire_text(url));
        send_latest(move(finished));
    };

    on_cursor_change = [this](Gfx::Cursor const& cursor) {
        auto cursor_message = message("cursor"sv);
        cursor_message.set("cursor"sv, ZweipunktProtocol::css_cursor_name(cursor));
        send_latest(move(cursor_message));
    };

    on_link_hover = [this](URL::URL const& url) {
        auto hover = message("link_hover"sv);
        hover.set("url"sv, wire_text(url));
        send_latest(move(hover));
    };
    on_link_unhover = [this] {
        auto hover = message("link_hover"sv);
        hover.set("url"sv, JsonValue {});
        send_latest(move(hover));
    };

    on_enter_tooltip_area = [this](ByteString const& text) {
        auto tooltip = message("tooltip"sv);
        tooltip.set("text"sv, wire_text(text));
        send_latest(move(tooltip));
    };
    on_leave_tooltip_area = [this] {
        auto tooltip = message("tooltip"sv);
        tooltip.set("text"sv, JsonValue {});
        send_latest(move(tooltip));
    };

    on_favicon_change = [this](Optional<Gfx::Bitmap const&> bitmap, Optional<URL::URL const&>) {
        auto favicon = message("favicon"sv);
        favicon.set("png"sv, JsonValue {});
        if (bitmap.has_value()) {
            auto png = Gfx::PNGWriter::encode(*bitmap);
            if (png.is_error() || png.value().size() > maximum_favicon_bytes) {
                dbgln("zweipunkt: view {}: not sending a favicon that cannot be encoded or is too large", m_id);
            } else if (auto base64 = encode_base64(png.value()); !base64.is_error()) {
                favicon.set("png"sv, base64.release_value());
            }
        }
        send_latest(move(favicon));
    };

    on_page_background_color_change = [this](Gfx::Color color) {
        if (m_last_sent_background_color == color || !m_client_knows_view)
            return;
        m_last_sent_background_color = color;
        auto background = message("background_color"sv);
        background.set("rgb"sv, wire_formatted("#{:02x}{:02x}{:02x}", color.red(), color.green(), color.blue()));
        send_latest(move(background));
    };

    on_find_in_page = [this](size_t current_match_index, Optional<size_t> const& total_match_count) {
        auto result = message("find_result"sv);
        result.set("query"sv, wire_text(m_find_query));
        auto has_match = !total_match_count.has_value() || *total_match_count > 0;
        result.set("index"sv, static_cast<u64>(has_match ? current_match_index + 1 : 0));
        if (total_match_count.has_value())
            result.set("total"sv, static_cast<u64>(*total_match_count));
        else
            result.set("total"sv, JsonValue {});
        send(result);
    };

    on_input_method_state_change = [this] {
        auto const& state = input_method_state();
        auto ime = message("ime"sv);
        ime.set("enabled"sv, state.is_enabled);
        ime.set("activation"sv, state.has_transient_activation);
        if (state.caret_rect.has_value()) {
            JsonObject caret;
            caret.set("x"sv, state.caret_rect->x().value());
            caret.set("y"sv, state.caret_rect->y().value());
            caret.set("width"sv, state.caret_rect->width().value());
            caret.set("height"sv, state.caret_rect->height().value());
            ime.set("caret"sv, move(caret));
        } else {
            ime.set("caret"sv, JsonValue {});
        }

        auto serialized = ime.serialized();
        if (serialized == m_last_sent_input_method_state)
            return;
        m_last_sent_input_method_state = move(serialized);
        send(ime);
    };

    on_console_message = [this](ConsoleOutput output) {
        ConsoleMessage kept;
        kept.time = output.timestamp;
        kept.url = console_url(url());
        auto set_location = [&](StackFrame const& frame) {
            // NB: The lines of a script without a name, as that of an event handler attribute, are not those of
            //     something that its reader could look up.
            if (!frame.file.has_value() || frame.file->is_empty())
                return;
            kept.file = ZweipunktProtocol::wire_text(*frame.file, maximum_console_url_bytes);
            kept.line = frame.line;
            kept.column = frame.column;
        };
        output.output.visit(
            [&](ConsoleLog const& log) {
                kept.level = "log"sv;
                switch (log.level) {
                case ConsoleLogLevel::Assert:
                case ConsoleLogLevel::Error:
                    kept.level = "error"sv;
                    break;
                case ConsoleLogLevel::Warn:
                    kept.level = "warn"sv;
                    break;
                case ConsoleLogLevel::Info:
                    kept.level = "info"sv;
                    break;
                case ConsoleLogLevel::Debug:
                    kept.level = "debug"sv;
                    break;
                default:
                    break;
                }

                StringBuilder text;
                if (log.text.has_value())
                    text.append(*log.text);
                for (size_t i = 0; !log.text.has_value() && i < log.arguments.size() && text.length() <= maximum_text_bytes; ++i) {
                    auto const& argument = log.arguments[i];
                    if (!text.is_empty())
                        text.append(' ');
                    if (argument.is_string())
                        text.append(argument.as_string());
                    else
                        text.append(argument.serialized());
                }
                kept.text = wire_text(text.string_view());
            },
            [&](ConsoleError const& error) {
                kept.level = "error"sv;
                kept.text = wire_formatted("{}: {}", error.name, error.message);
                if (!error.trace.is_empty())
                    set_location(error.trace.first());
            },
            [&](ConsoleTrace const& trace) {
                kept.level = "trace"sv;
                kept.text = wire_text(trace.label);
                if (!trace.stack.is_empty())
                    set_location(trace.stack.first());
            },
            [](ConsoleGroupEnd const&) { });
        if (!kept.level.is_empty())
            keep_console_message(move(kept));
    };

    // A resource that the page asked for and did not get is an error in its console, as in other browsers.
    on_network_request_started = [this](u64 request_id, URL::URL const& url, ByteString const& method, Vector<HTTP::Header> const& headers, ByteBuffer body, Optional<String> initiator_type, String, bool is_navigation_request, Web::Fetch::Infrastructure::RequestPriority) {
        forget_requests_of_another_page();
        // NB: A process that connects anew for its requests numbers them from the start.
        m_page_requests.remove(request_id);
        if (is_navigation_request)
            return;
        did_start_network_request(request_id, url, method, headers, body, initiator_type);
        // NB: A request that the page gives up, as with abort() or by going to another page, has no end.
        if (m_page_requests.size() >= maximum_known_page_requests)
            m_page_requests.take_first();
        // NB: What the parser asks for ahead of the elements has no initiator type, as a few other requests.
        m_page_requests.set(request_id, { ZweipunktProtocol::wire_text(ByteString::formatted("{} {}", method, url), maximum_console_url_bytes), !initiator_type.has_value() });
    };
    on_network_response_headers_received = [this](u64 request_id, u32 status_code, Optional<String> const& reason_phrase, Vector<HTTP::Header> const& headers, Requests::CacheState cache_state) {
        did_receive_network_response(request_id, status_code, reason_phrase, headers, cache_state);
        if (status_code < 400)
            return;
        auto request = m_page_requests.take(request_id);
        if (!request.has_value())
            return;
        if (reason_phrase.has_value() && !reason_phrase->is_empty())
            keep_failed_request(*request, ByteString::formatted("{} ({})", status_code, *reason_phrase));
        else
            keep_failed_request(*request, ByteString::number(status_code));
    };
    on_network_response_body_received = [this](u64 request_id, ByteBuffer data) {
        did_receive_network_response_body(request_id, data);
    };
    on_network_request_finished = [this](u64 request_id, u64 body_size, Requests::RequestTimingInfo const&, Optional<Requests::NetworkError> const& network_error) {
        did_end_network_request(request_id, body_size, network_error);
        auto request = m_page_requests.take(request_id);
        if (request.has_value() && network_error.has_value())
            keep_failed_request(*request, ByteString::formatted("failed: {}", Requests::network_error_to_string(*network_error)));
    };

    on_web_content_crashed = [this](WebContentCrashReason reason) {
        // Nothing is left of the page that asked.
        withdraw_page_requests();
        m_page_requests.clear();
        m_network_requests_under_way.clear();
        m_requests_failed_ahead.clear();
        end_hint_session(HintSessionEnd::Cancelled);
        m_hint_activations.clear();
        m_hint_clicks.clear();
        m_held_up_wait.clear();
        fail_pending_requests("the page crashed"sv);
        fail_pending_screenshot("the page crashed"sv);
        fail_element_requests("the page crashed"sv);

        auto crashed = message("crashed"sv);
        crashed.set("reason"sv, reason == WebContentCrashReason::RejectedIPC ? "rejected_ipc"sv : "process_crash"sv);
        send(crashed);
        stop_sending_frame();
    };

    on_top_level_navigation_commit = [this] {
        forget_requests_of_another_page();
        // What a document asked is over once another document takes its place.
        auto document_id = traversable().active_document().id();
        if (m_active_document_id == document_id)
            return;
        m_active_document_id = document_id;
        close_pickers_of_page();
        withdraw_page_requests();
        m_requests_failed_ahead.clear();
        end_hint_session(HintSessionEnd::Cancelled);
        m_hint_activations.clear();
        m_hint_clicks.clear();
        m_held_up_wait.clear();
        // NB: The load of this document is waited for in place of what the one before it asked the network for.
        for (auto& [id, element] : m_element_requests)
            element.requests_before = {};
        fail_pending_requests("the page went to another document"sv);
        // A page that goes on to show the next document still takes the screenshot.
        if (m_pending_screenshot.has_value() && m_pending_screenshot->page != &page())
            fail_pending_screenshot("the page went to another document"sv);

        // What waits for an element goes on in this document. A page of another process may not answer what it was
        // asked, so this one is asked.
        Vector<u64> unanswered;
        for (auto const& [id, element] : m_element_requests) {
            if (element.question != 0 && element.asked.ptr() != &page())
                unanswered.append(id);
        }
        for (auto id : unanswered)
            ask_about_element(id);
    };

    on_close = [this] {
        close_for_page();
    };

    on_hints_collected = [this](WebContentPage& page, u64 request_id, JsonValue const& result) {
        did_collect_hints(page, request_id, result);
    };
    on_hint_activation_prepared = [this](WebContentPage& page, u64 request_id, JsonValue const& result) {
        did_prepare_hint_activation(page, request_id, result);
    };
    on_hint_activation_finished = [this](WebContentPage& page, u64 request_id, bool clicked) {
        did_finish_hint_activation(page, request_id, clicked);
    };
    on_script_evaluated = [this](WebContentPage& page, u64 request_id, bool threw, String const& json_or_message) {
        did_evaluate_script(page, request_id, threw, json_or_message);
    };
    on_element_acted = [this](WebContentPage& page, u64 question, JsonValue const& result) {
        did_act_on_element(page, question, result);
    };
    on_document_source = [this](WebContentPage& page, u64 request_id, bool failed, String const& source_or_message) {
        did_get_document_source(page, request_id, failed, source_or_message);
    };

    on_new_web_view = [this](auto, auto, CanonicalTraversable& traversable) {
        if (auto* view = m_server.open_view({}, *this, traversable))
            return view->handle();
        // Otherwise the page gets the window it asked for, which nobody is shown and which closes once its URL is known.
        auto& popup = adopt_child_web_view(HeadlessWebView::create_child(*this, traversable, IsOwnedByParent::No, m_is_shown_to_a_user));
        watch_blocked_popup(popup);
        return popup.handle();
    };

    on_request_alert = [this](Utf16String const& text) {
        JsonObject dialog;
        dialog.set("kind"sv, "alert"sv);
        dialog.set("message"sv, wire_text(text));
        dialog.set("default"sv, JsonValue {});
        dialog.set("origin"sv, wire_text(url().origin().serialize()));
        open_dialog(Web::PendingDialog::Alert, move(dialog));
    };

    on_request_confirm = [this](Utf16String const& text) {
        JsonObject dialog;
        dialog.set("kind"sv, "confirm"sv);
        dialog.set("message"sv, wire_text(text));
        dialog.set("default"sv, JsonValue {});
        dialog.set("origin"sv, wire_text(url().origin().serialize()));
        open_dialog(Web::PendingDialog::Confirm, move(dialog));
    };

    on_request_prompt = [this](Utf16String const& text, Utf16String const& default_text) {
        JsonObject dialog;
        dialog.set("kind"sv, "prompt"sv);
        dialog.set("message"sv, wire_text(text));
        dialog.set("default"sv, wire_text(default_text));
        dialog.set("origin"sv, wire_text(url().origin().serialize()));
        if (open_dialog(Web::PendingDialog::Prompt, move(dialog)))
            m_pending_prompt_text = default_text;
    };

    on_request_set_prompt_text = [this](Utf16String const& text) {
        m_pending_prompt_text = text;
        for (auto& request : m_open_requests) {
            if (request.kind != RequestKind::Dialog)
                continue;
            request.message.set("default"sv, wire_text(text));
            auto update = message("dialog_update"sv);
            update.set("id"sv, request.id);
            update.set("default"sv, wire_text(text));
            send(update);
        }
    };

    on_request_before_unload = [this](String const& source, Function<void(bool)> on_complete) {
        JsonObject dialog;
        dialog.set("kind"sv, "beforeunload"sv);
        dialog.set("message"sv, ""sv);
        dialog.set("default"sv, JsonValue {});
        dialog.set("origin"sv, wire_text(source));
        withdraw_requests(RequestKind::Dialog);
        auto id = open_request(RequestKind::Dialog, move(dialog));
        if (!id.has_value()) {
            on_complete(true);
            return;
        }
        m_before_unload = BeforeUnload { *id, move(on_complete) };
    };

    on_request_select_dropdown = [this](u64 request_id, Gfx::IntRect select_rect, float, Vector<Web::HTML::SelectItem> items) {
        // FIXME: Send the client the suggestions of a text field. They come again with each character that is typed, so
        //        they cannot be a request that waits for an answer.
        if (any_of(items, [](Web::HTML::SelectItem const& item) { return item.has<Web::HTML::DataListSuggestion>(); })) {
            select_dropdown_closed(request_id, {});
            return;
        }

        auto option_to_json = [](Web::HTML::SelectItemOption const& option, Optional<String> const& group) {
            JsonObject item;
            item.set("id"sv, option.id);
            item.set("label"sv, wire_text(option.label));
            item.set("selected"sv, option.selected);
            item.set("disabled"sv, option.disabled);
            item.set("group"sv, string_or_null(group));
            return item;
        };

        JsonArray json_items;
        for (auto const& item : items) {
            item.visit(
                [&](Web::HTML::SelectItemOption const& option) {
                    json_items.must_append(option_to_json(option, {}));
                },
                [&](Web::HTML::SelectItemOptionGroup const& group) {
                    auto label = wire_text(group.label);
                    for (auto const& option : group.items)
                        json_items.must_append(option_to_json(option, label));
                },
                [&](Web::HTML::SelectItemSeparator const&) {
                    JsonObject separator;
                    separator.set("separator"sv, true);
                    json_items.must_append(move(separator));
                },
                [](Web::HTML::DataListSuggestion const&) { VERIFY_NOT_REACHED(); });
        }

        JsonObject select;
        select.set("x"sv, select_rect.x());
        select.set("y"sv, select_rect.bottom());
        select.set("min_width"sv, select_rect.width());
        select.set("items"sv, move(json_items));
        withdraw_requests(RequestKind::Select);
        m_select_dropdown_request_id = request_id;
        if (!open_request(RequestKind::Select, move(select)).has_value())
            select_dropdown_closed(request_id, {});
    };

    // The page closed the dropdown itself, such as when the select went away.
    on_close_select_dropdown = [this] {
        withdraw_requests(RequestKind::Select);
        m_select_dropdown_request_id.clear();
    };

    on_request_file_picker = [this](Web::HTML::FileFilter const& accepted_file_types, Web::HTML::AllowMultipleFiles allow_multiple_files) {
        JsonArray accept;
        for (auto const& filter : accepted_file_types.filters) {
            filter.visit(
                [&](Web::HTML::FileFilter::FileType type) {
                    switch (type) {
                    case Web::HTML::FileFilter::FileType::Audio:
                        accept.must_append("audio/*"sv);
                        break;
                    case Web::HTML::FileFilter::FileType::Image:
                        accept.must_append("image/*"sv);
                        break;
                    case Web::HTML::FileFilter::FileType::Video:
                        accept.must_append("video/*"sv);
                        break;
                    }
                },
                [&](Web::HTML::FileFilter::MimeType const& mime_type) {
                    accept.must_append(wire_text(mime_type.value));
                },
                [&](Web::HTML::FileFilter::Extension const& extension) {
                    accept.must_append(wire_formatted(".{}", extension.value));
                });
        }

        JsonObject picker;
        picker.set("multiple"sv, allow_multiple_files == Web::HTML::AllowMultipleFiles::Yes);
        picker.set("accept"sv, move(accept));
        picker.set("directory"sv, JsonValue {});
        withdraw_requests(RequestKind::FilePicker);
        if (!open_request(RequestKind::FilePicker, move(picker)).has_value())
            file_picker_closed({});
    };

    on_request_color_picker = [this](Color current_color) {
        JsonObject picker;
        picker.set("current"sv, wire_formatted("#{:02x}{:02x}{:02x}", current_color.red(), current_color.green(), current_color.blue()));
        withdraw_requests(RequestKind::ColorPicker);
        if (!open_request(RequestKind::ColorPicker, move(picker)).has_value())
            color_picker_update({}, Web::HTML::ColorPickerUpdateState::Closed);
    };

    on_request_date_picker = [this](Utf16String const& input_type, Utf16String const& value, Utf16String const& minimum, Utf16String const& maximum) {
        JsonObject picker;
        picker.set("input_type"sv, wire_text(input_type));
        picker.set("value"sv, wire_text(value));
        picker.set("min"sv, wire_text(minimum));
        picker.set("max"sv, wire_text(maximum));
        withdraw_requests(RequestKind::DatePicker);
        if (!open_request(RequestKind::DatePicker, move(picker)).has_value())
            date_picker_closed({});
    };

    on_request_permission = [this](PermissionPromptRequest const& request, PermissionPromptCallback on_outcome) {
        JsonObject permission;
        permission.set("name"sv, Web::Permissions::to_string(request.name));
        permission.set("origin"sv, wire_text(request.top_level_origin.serialize()));
        permission.set("is_file"sv, request.is_file);
        // A notice tells the user that the system keeps the feature from the browser. Its answer decides nothing.
        if (request.kind == PermissionPromptKind::SystemDeniedNotice)
            permission.set("kind"sv, "system_denied_notice"sv);

        auto id = open_request(RequestKind::Permission, move(permission));
        if (!id.has_value()) {
            on_outcome(Web::Permissions::PromptOutcome::Dismissed);
            return;
        }
        m_permission_callbacks.set(*id, move(on_outcome));
        m_permission_requests.set(*id, request);
        if (m_client_knows_view && asks_client(RequestKind::Permission))
            did_show_permission_prompt(request);
    };

    on_cancel_permission_prompt = [this](PermissionPromptRequest const& request) {
        Vector<u64> cancelled_ids;
        for (auto const& [id, pending] : m_permission_requests) {
            if (pending.is_same_request_as(request))
                cancelled_ids.append(id);
        }
        for (auto id : cancelled_ids) {
            m_permission_requests.remove(id);
            m_permission_callbacks.remove(id);
            m_open_requests.remove_all_matching([&](auto const& open) { return open.id == id; });
            auto cancelled = message("permission_cancelled"sv);
            cancelled.set("id"sv, id);
            send(cancelled);
        }
    };

    on_request_external_url_confirmation = [this](URL::URL const& url, URL::Origin const&, ExternalURLHandler const& handler, Function<void(bool)> on_complete) {
        JsonObject external;
        external.set("url"sv, wire_text(url));
        external.set("application"sv, wire_text(handler.application_name()));
        auto id = open_request(RequestKind::ExternalURL, move(external));
        if (!id.has_value()) {
            on_complete(false);
            return;
        }
        m_external_url_callbacks.set(*id, move(on_complete));
    };
}

ZweipunktWebView::~ZweipunktWebView()
{
    // ViewImplementation answers the completions that are still asked for once the members of this class are gone.
    on_completed_js_console_input.clear();
}

JsonObject ZweipunktWebView::message(StringView type) const
{
    JsonObject object;
    object.set("type"sv, type);
    object.set("view"sv, m_id);
    return object;
}

void ZweipunktWebView::send(JsonObject const& object)
{
    // An answer to a control connection goes there whether or not the client knows the view.
    auto request = object.get("request"sv);
    if (m_client_knows_view || (request.has_value() && ZweipunktServer::control_connection_of(*request).has_value()))
        m_server.send(object);
}

void ZweipunktWebView::send_latest(JsonObject message)
{
    if (!m_client_knows_view)
        return;
    auto type = message.get_string("type"sv).value();
    auto held = m_held_messages.find_first_index_if([&](auto const& held) { return held.get_string("type"sv) == type; });
    if (held.has_value() && type == "state"sv) {
        // NB: A load_finished that is held stays behind the state.
        m_held_messages[*held] = move(message);
    } else {
        if (held.has_value())
            m_held_messages.remove(*held);
        m_held_messages.append(move(message));
    }
    send_held_messages();
}

void ZweipunktWebView::send_held_messages()
{
    if (m_held_messages.is_empty() || m_server.connection_is_behind() || !m_server.client_has_read(m_end_of_sent_latest_messages))
        return;
    auto held_messages = move(m_held_messages);
    for (auto const& message : held_messages)
        send(message);
    m_end_of_sent_latest_messages = m_server.end_of_stream();
}

void ZweipunktWebView::did_start_download()
{
    if (closes_for_download())
        close_for_page();
}

void ZweipunktWebView::close_for_page()
{
    withdraw_page_requests();
    end_hint_session(HintSessionEnd::Cancelled);
    will_close();
    auto closed = message("view_closed"sv);
    closed.set("reason"sv, "closed"sv);
    send(closed);
    m_server.view_did_close({}, m_id);
}

void ZweipunktWebView::send_error(StringView text, JsonValue request)
{
    m_server.send_error(m_id, text, move(request));
}

void ZweipunktWebView::confirm_command(JsonObject const& object)
{
    auto request = echoed(object, "request"sv);
    if (!ZweipunktServer::control_connection_of(request).has_value())
        return;
    auto done = message("done"sv);
    done.set("request"sv, move(request));
    send(done);
}

void ZweipunktWebView::fail_pending_requests(StringView text)
{
    auto requests = move(m_pending_requests);
    for (auto& [id, pending] : requests)
        send_error(text, move(pending.request));
}

void ZweipunktWebView::drop_requests_from(Optional<u64> control_connection)
{
    auto is_dropped = [&](JsonValue const& request) {
        return ZweipunktServer::control_connection_of(request) == control_connection;
    };
    m_pending_requests.remove_all_matching([&](auto, auto const& pending) { return is_dropped(pending.request); });
    m_element_requests.remove_all_matching([&](auto, auto& element) {
        if (!is_dropped(element.request))
            return false;
        element.timeout->stop();
        element.retry->stop();
        return true;
    });
    if (m_pending_screenshot.has_value() && is_dropped(m_pending_screenshot->request))
        (void)take_pending_screenshot();
}

JsonValue ZweipunktWebView::open_dialog_message() const
{
    for (auto const& request : m_open_requests) {
        if (request.kind == RequestKind::Dialog)
            return request.message;
    }
    return {};
}

Optional<String> ZweipunktWebView::load_error() const
{
    if (!has_traversable())
        return {};
    return traversable().active_document().load_failure().map([](auto const& reason) { return wire_text(reason); });
}

Optional<u16> ZweipunktWebView::response_status() const
{
    if (!has_traversable())
        return {};
    return traversable().active_document().response_status();
}

void ZweipunktWebView::add_state_to(JsonObject& answer) const
{
    answer.set("url"sv, wire_text(displayed_url()));
    answer.set("title"sv, wire_text(title()));
    answer.set("loading"sv, is_loading());
    answer.set("dialog"sv, open_dialog_message());
    JsonArray pickers;
    for (auto const& request : m_open_requests) {
        if (request.kind != RequestKind::Dialog)
            pickers.must_append(request.message);
    }
    if (!pickers.is_empty())
        answer.set("pickers"sv, move(pickers));
    if (auto status = response_status(); status.has_value())
        answer.set("status"sv, *status);
    if (auto error = load_error(); error.has_value())
        answer.set("load_error"sv, error.release_value());
    answer.set("errors"sv, m_console_error_count);
}

JsonObject ZweipunktWebView::description() const
{
    JsonObject object;
    object.set("view"sv, m_id);
    object.set("url"sv, wire_text(displayed_url()));
    object.set("title"sv, wire_text(title()));
    object.set("loading"sv, is_loading());
    object.set("can_go_back"sv, can_navigate_back());
    object.set("can_go_forward"sv, can_navigate_forward());
    object.set("zoom"sv, zoom_level());
    object.set("width"sv, m_viewport_size.width().value());
    object.set("height"sv, m_viewport_size.height().value());
    object.set("dpr"sv, m_device_pixel_ratio);
    return object;
}

void ZweipunktWebView::did_change_state()
{
    schedule_state();
}

void ZweipunktWebView::update_zoom()
{
    HeadlessWebView::update_zoom();
    schedule_state();
}

// One navigation changes several parts of the state, and the client gets the whole of it once.
void ZweipunktWebView::schedule_state()
{
    if (m_state_scheduled)
        return;
    m_state_scheduled = true;
    Core::deferred_invoke([weak_this = make_weak_ptr<ZweipunktWebView>()] {
        if (!weak_this)
            return;
        weak_this->m_state_scheduled = false;
        weak_this->send_state();
    });
}

void ZweipunktWebView::send_state()
{
    auto state = message("state"sv);
    state.set("url"sv, wire_text(displayed_url()));
    state.set("title"sv, wire_text(title()));
    state.set("loading"sv, is_loading());
    state.set("can_go_back"sv, can_navigate_back());
    state.set("can_go_forward"sv, can_navigate_forward());
    state.set("zoom"sv, zoom_level());

    auto serialized = state.serialized();
    if (serialized == m_last_sent_state)
        return;
    m_last_sent_state = move(serialized);
    send_latest(move(state));
}

// A new client, or a view that gets the focus again, is sent the state even when it repeats the last one sent.
void ZweipunktWebView::resend_input_method_state()
{
    m_last_sent_input_method_state = {};
    if (on_input_method_state_change)
        on_input_method_state_change();
}

void ZweipunktWebView::client_went_away()
{
    // The labels were for the client that asked for them, as are the answers it waits for.
    end_hint_session(HintSessionEnd::Silently);
    drop_requests_from({});
    m_client_knows_view = false;
    for (auto& request : m_open_requests)
        request.client_is_asked = false;
    m_held_messages.clear();
    m_end_of_sent_latest_messages = 0;
    m_frame_in_flight = false;
    m_frame_needs_full = true;
    m_remaining_bands.clear();
    m_shared_frame_buffer = nullptr;
    m_retired_shared_frame_buffer = nullptr;
    m_held_mouse_buttons = MouseButton::None;
    update_visibility();
}

// A view is visible to a client that knows it and has not hidden it; the visibility the last client chose comes back
// for the next one. Its page renders then, and while a screenshot of it is being taken. The page of a view with an
// owner always renders: to its scripts a page that a program works on is in no background tab, whose animation frames
// and observers do not run and whose timers are slowed.
void ZweipunktWebView::update_visibility()
{
    if (is_visible_to_client())
        schedule_frame_flush();
    else
        stop_sending_frame();
    release_hidden_frame_buffers();
    // NB: The pages of a view with an owner may capture while a client shows the view.
    if (m_owner.has_value()) {
        traversable().for_each_hosting_page([](WebContentPage& page) {
            page.client().update_capture_permissions();
        });
    }

    auto renders = is_visible_to_client() || m_pending_screenshot.has_value() || m_owner.has_value();
    if (renders == m_renders)
        return;
    m_renders = renders;
    set_system_visibility_state(renders ? Web::HTML::VisibilityState::Visible : Web::HTML::VisibilityState::Hidden);
}

void ZweipunktWebView::stop_sending_frame()
{
    m_remaining_bands.clear();
    m_frame_needs_full = true;
    m_server.stop_sending_frames(*this);
}

// A view that no client is shown needs no segment and no pixels to compress until it is shown, when it sends a whole
// frame anyway. The segment goes once the client is done with the frame in it.
void ZweipunktWebView::release_hidden_frame_buffers()
{
    if (is_visible_to_client() || m_frame_in_flight)
        return;
    m_shared_frame_buffer = nullptr;
    m_retired_shared_frame_buffer = nullptr;
    m_frame_encoder.release_scratch();
}

void ZweipunktWebView::client_stopped_using_shared_memory()
{
    m_shared_frame_buffer = nullptr;
    m_retired_shared_frame_buffer = nullptr;
    m_frame_needs_full = true;
    schedule_frame_flush();
}

void ZweipunktWebView::client_changed()
{
    client_went_away();
    m_client_knows_view = true;
    update_visibility();
    m_last_sent_state = {};
    m_last_sent_background_color.clear();
    send_state();
    resend_input_method_state();
    if (auto color = page_background_color(); color.alpha() != 0)
        on_page_background_color_change(color);
    ask_client_what_is_open();
    if (m_console_enabled)
        send_kept_console_messages_to_client();
    schedule_frame_flush();
}

void ZweipunktWebView::client_cannot_use_shared_memory()
{
    m_shared_frame_buffer = nullptr;
    m_retired_shared_frame_buffer = nullptr;
    m_frame_in_flight = false;
    m_frame_needs_full = true;
    schedule_frame_flush();
}

void ZweipunktWebView::did_accept_presented_backing_store(i32, Gfx::IntRect damage_rect)
{
    m_pending_damage = m_pending_damage.has_value() ? m_pending_damage->united(damage_rect) : damage_rect;
    schedule_frame_flush();
}

void ZweipunktWebView::schedule_frame_flush()
{
    if (m_frame_flush_scheduled)
        return;
    m_frame_flush_scheduled = true;
    Core::deferred_invoke([weak_this = make_weak_ptr<ZweipunktWebView>()] {
        if (!weak_this)
            return;
        weak_this->m_frame_flush_scheduled = false;
        weak_this->flush_frame();
    });
}

void ZweipunktWebView::flush_frame()
{
    // The client has one frame record at a time. What changes meanwhile is sent once it has acknowledged that. A view the
    // client has hidden sends nothing.
    auto has_frame_to_send = m_frame_needs_full || m_remaining_bands.has_value() || m_pending_damage.has_value();
    if (!is_visible_to_client() || m_frame_in_flight || !has_frame_to_send) {
        m_server.stop_waiting_for_frame_turn(*this);
        return;
    }

    auto frame = backing_stores().displayed_frame();
    auto bitmap = frame.has_value() && frame->shared_image_buffer ? frame->shared_image_buffer->bitmap_if_present() : nullptr;
    if (!bitmap) {
        // The frame is sent once it is presented.
        m_server.stop_waiting_for_frame_turn(*this);
        return;
    }

    // NB: The views share the connection; this one may have to wait for its turn, and is told when it has it.
    if (!m_server.begin_frame_turn(*this))
        return;
    ScopeGuard end_turn = [&] {
        m_server.end_frame_turn(*this, m_remaining_bands.has_value());
    };

    // NB: A backing store can be larger than the frame presented in it.
    Gfx::IntSize frame_size { min(frame->size.width(), bitmap->width()), min(frame->size.height(), bitmap->height()) };
    if (auto result = send_frame(*bitmap, frame_size, frame->device_pixel_ratio); result.is_error()) {
        // What the frame would have shown is sent with the next one, whole.
        dbgln("zweipunkt: view {}: cannot send a frame: {}", m_id, result.error());
        m_frame_needs_full = true;
        m_remaining_bands.clear();
    }
}

ErrorOr<bool> ZweipunktWebView::write_frame_to_shared_memory(Gfx::Bitmap const& bitmap, Gfx::IntSize frame_size, Gfx::IntRect rect, bool whole_frame)
{
    auto row_stride = static_cast<size_t>(frame_size.width()) * 4;
    auto frame_bytes = row_stride * frame_size.height();

    auto announced_new_segment = false;
    if (!m_shared_frame_buffer || m_shared_frame_buffer->size() < frame_bytes) {
        auto buffer = TRY(ZweipunktSharedFrameBuffer::create(frame_bytes));
        m_retired_shared_frame_buffer = move(m_shared_frame_buffer);
        m_shared_frame_buffer = move(buffer);

        auto shm = message("shm"sv);
        shm.set("name"sv, wire_text(m_shared_frame_buffer->name()));
        shm.set("size"sv, static_cast<u64>(m_shared_frame_buffer->size()));
        send(shm);
        announced_new_segment = true;
    }

    if (announced_new_segment || whole_frame || m_shared_frame_size != frame_size)
        rect = { {}, frame_size };
    m_shared_frame_size = frame_size;

    auto offset = rect.y() * row_stride + static_cast<size_t>(rect.x()) * 4;
    ZweipunktFrameEncoder::copy_pixels(bitmap, rect, m_shared_frame_buffer->bytes().slice(offset), row_stride);
    return announced_new_segment;
}

ErrorOr<void> ZweipunktWebView::send_frame(Gfx::Bitmap const& bitmap, Gfx::IntSize frame_size, double device_pixel_ratio)
{
    Gfx::IntRect frame_rect { {}, frame_size };
    if (frame_rect.is_empty())
        return {};

    if (frame_size != m_last_sent_frame_size)
        m_frame_needs_full = true;
    if (m_frame_needs_full)
        m_remaining_bands.clear();

    Gfx::IntRect rect;
    u8 flags = 0;
    if (m_remaining_bands.has_value()) {
        rect = m_remaining_bands->intersected(frame_rect);
        if (rect.is_empty()) {
            m_remaining_bands.clear();
            return {};
        }
    } else if (m_frame_needs_full) {
        rect = frame_rect;
        flags |= ZweipunktProtocol::frame_flag_full;
        m_pending_damage.clear();
    } else {
        if (!m_pending_damage.has_value())
            return {};
        rect = m_pending_damage->intersected(frame_rect);
        m_pending_damage.clear();
        if (rect.is_empty())
            return {};
    }

    auto encoding_started = MonotonicTime::now();
    auto encoding = ZweipunktProtocol::FrameEncoding::Raw;
    if (m_server.client_uses_shared_memory()) {
        auto announced_new_segment = write_frame_to_shared_memory(bitmap, frame_size, rect, (flags & ZweipunktProtocol::frame_flag_full) != 0);
        if (announced_new_segment.is_error()) {
            dbgln("zweipunkt: view {}: cannot share a frame in memory: {}", m_id, announced_new_segment.error());
        } else {
            encoding = ZweipunktProtocol::FrameEncoding::Shm;
            m_remaining_bands.clear();
            if (announced_new_segment.value()) {
                rect = frame_rect;
                flags |= ZweipunktProtocol::frame_flag_full;
            }
        }
    }

    if (encoding != ZweipunktProtocol::FrameEncoding::Shm) {
        auto row_bytes = static_cast<size_t>(rect.width()) * 4;
        auto rows_per_record = static_cast<int>(max<size_t>(1, maximum_pixel_bytes_per_record / row_bytes));
        if (rect.height() > rows_per_record) {
            m_remaining_bands = Gfx::IntRect { rect.x(), rect.y() + rows_per_record, rect.width(), rect.height() - rows_per_record };
            rect.set_height(rows_per_record);
            flags |= ZweipunktProtocol::frame_flag_more;
        } else {
            m_remaining_bands.clear();
        }

        if (m_server.client_accepts_zstd() && row_bytes * rect.height() >= minimum_pixel_bytes_to_compress)
            encoding = ZweipunktProtocol::FrameEncoding::Zstd;
    }

    ZweipunktProtocol::FrameHeader header {
        .seq = m_frame_seq + 1,
        .view = m_id,
        .width = static_cast<u32>(frame_size.width()),
        .height = static_cast<u32>(frame_size.height()),
        .dpr = device_pixel_ratio,
        .damage_x = static_cast<u32>(rect.x()),
        .damage_y = static_cast<u32>(rect.y()),
        .damage_width = static_cast<u32>(rect.width()),
        .damage_height = static_cast<u32>(rect.height()),
        .encoding = encoding,
        .flags = flags,
    };

    ByteBuffer record;
    ZweipunktProtocol::begin_record(record, ZweipunktProtocol::RecordKind::Frame);
    ZweipunktProtocol::append_frame_header(record, header);
    switch (encoding) {
    case ZweipunktProtocol::FrameEncoding::Raw:
        TRY(m_frame_encoder.append_raw(record, bitmap, rect));
        break;
    case ZweipunktProtocol::FrameEncoding::Zstd:
        // Pixels that do not compress go as they are.
        if (!TRY(m_frame_encoder.append_zstd(record, bitmap, rect))) {
            header.encoding = encoding = ZweipunktProtocol::FrameEncoding::Raw;
            record.resize(ZweipunktProtocol::record_header_size);
            ZweipunktProtocol::append_frame_header(record, header);
            TRY(m_frame_encoder.append_raw(record, bitmap, rect));
        }
        break;
    case ZweipunktProtocol::FrameEncoding::Shm: {
        // The frame starts at the beginning of the segment.
        u64 offset = 0;
        record.append(&offset, sizeof(offset));
        break;
    }
    }
    TRY(ZweipunktProtocol::finish_record(record));

    // Whole frames are rare, and their cost is what a slow connection or a large view shows first.
    if (flags & ZweipunktProtocol::frame_flag_full) {
        static constexpr Array encoding_names = { "raw"sv, "zstd"sv, "shm"sv };
        dbgln("zweipunkt: view {}: whole frame {}x{}@{} as {}: {} bytes in {} ms", m_id, frame_size.width(), frame_size.height(), device_pixel_ratio, encoding_names[to_underlying(encoding)], record.size(), (MonotonicTime::now() - encoding_started).to_milliseconds());
    }

    ++m_frame_seq;
    m_frame_in_flight = true;
    m_frame_needs_full = false;
    m_last_sent_frame_size = frame_size;
    m_server.send_record(move(record));
    return {};
}

void ZweipunktWebView::handle_frame_ack(JsonObject const& ack)
{
    if (!m_frame_in_flight || ack.get_u32("seq"sv) != m_frame_seq)
        return;

    m_frame_in_flight = false;
    m_retired_shared_frame_buffer = nullptr;
    release_hidden_frame_buffers();
    if (m_frame_needs_full || m_remaining_bands.has_value() || m_pending_damage.has_value())
        schedule_frame_flush();
}

void ZweipunktWebView::set_viewport(JsonObject const& object)
{
    // The client sizes the views that it shows, to the windows of its user.
    auto request = echoed(object, "request"sv);
    if (ZweipunktServer::control_connection_of(request).has_value() && is_visible_to_client()) {
        send_error("the client shows the view and gives it its size"sv, move(request));
        return;
    }
    auto viewport = viewport_from(object, { m_viewport_size, m_device_pixel_ratio }, m_server.viewport_area_left_for(this));
    if (viewport.is_error()) {
        send_error(viewport.error().string_literal(), move(request));
        return;
    }
    m_device_pixel_ratio = viewport.value().device_pixel_ratio;
    reset_viewport_size(viewport.value().size);
    m_frame_needs_full = true;
    if (!ZweipunktServer::control_connection_of(request).has_value())
        return;
    // The answer has the size that the view took, which can be less than was asked for.
    auto done = message("done"sv);
    done.set("request"sv, move(request));
    done.set("width"sv, m_viewport_size.width().value());
    done.set("height"sv, m_viewport_size.height().value());
    done.set("dpr"sv, m_device_pixel_ratio);
    send(done);
}

void ZweipunktWebView::handle_message(StringView type, JsonObject const& object)
{
    if (type == "frame_ack"sv) {
        handle_frame_ack(object);
    } else if (type == "mouse"sv) {
        handle_mouse(object);
    } else if (type == "key"sv) {
        handle_key(object);
    } else if (type == "text"sv) {
        if (auto text = object.get_string("text"sv); text.has_value() && !text->is_empty())
            commit_text_from_input_method(Utf16String::from_utf8(*text));
    } else if (type == "set_viewport"sv) {
        set_viewport(object);
    } else if (type == "set_visibility"sv) {
        m_visible_to_client = object.get_bool("visible"sv).value_or(true);
        update_visibility();
        ask_client_what_is_open();
    } else if (type == "set_focus"sv) {
        auto focused = object.get_bool("focused"sv).value_or(true);
        set_has_system_focus(focused);
        if (focused)
            resend_input_method_state();
    } else if (type == "load"sv) {
        handle_load(object);
    } else if (type == "load_html"sv) {
        auto html = object.get_string("html"sv);
        if (!html.has_value()) {
            send_error("load_html needs html"sv, echoed(object, "request"sv));
            return;
        }
        load_html(*html);
        confirm_command(object);
    } else if (type == "reload"sv) {
        reload(object.get_bool("bypass_cache"sv).value_or(false) ? BypassCache::Yes : BypassCache::No);
        confirm_command(object);
    } else if (type == "stop"sv) {
        stop_loading();
        confirm_command(object);
    } else if (type == "history"sv) {
        handle_history(object);
    } else if (type == "zoom"sv) {
        auto operation = object.get_string("op"sv).value_or({});
        if (operation == "in"sv)
            zoom_in();
        else if (operation == "out"sv)
            zoom_out();
        else if (operation == "reset"sv)
            reset_zoom();
        else
            send_error("zoom needs op in, out or reset"sv);
    } else if (type == "find"sv) {
        handle_find(object);
    } else if (type == "find_step"sv) {
        if (object.get_string("direction"sv).value_or({}) == "previous"sv)
            find_in_page_previous_match();
        else
            find_in_page_next_match();
    } else if (type == "edit"sv) {
        handle_edit(object);
    } else if (type == "paste"sv) {
        handle_paste(object);
    } else if (type == "request_selection"sv) {
        handle_request_selection(object);
    } else if (type == "screenshot"sv) {
        handle_screenshot(object);
    } else if (type == "eval"sv) {
        handle_eval(object);
    } else if (type == "complete"sv) {
        handle_complete(object);
    } else if (type.is_one_of("click"sv, "fill"sv, "press"sv, "hover"sv, "wait_for"sv, "wait_for_load"sv, "request_snapshot"sv)) {
        handle_element_request(type, object);
    } else if (type == "set_console"sv) {
        m_console_enabled = object.get_bool("enabled"sv).value_or(false);
        if (m_console_enabled)
            send_kept_console_messages_to_client();
    } else if (type == "request_console"sv) {
        handle_request_console(object);
    } else if (type == "request_network"sv) {
        handle_request_network(object);
    } else if (type == "hints"sv) {
        handle_hints(object);
    } else if (type == "hints_narrow"sv) {
        handle_hints_narrow(object);
    } else if (type == "hints_end"sv) {
        handle_hints_end(object);
    } else if (type == "request_source"sv) {
        handle_request_source(object);
    } else if (type == "dialog_closed"sv) {
        handle_dialog_closed(object);
    } else if (type == "select_closed"sv) {
        handle_select_closed(object);
    } else if (type == "file_picker_closed"sv) {
        handle_file_picker_closed(object);
    } else if (type == "color_picker_closed"sv) {
        handle_color_picker_closed(object);
    } else if (type == "date_picker_closed"sv) {
        handle_date_picker_closed(object);
    } else if (type == "permission_closed"sv) {
        handle_permission_closed(object);
    } else if (type == "external_url_closed"sv) {
        handle_external_url_closed(object);
    }
}

static Web::MouseEvent mouse_event(Web::MouseEvent::Type type, Gfx::IntPoint position, MouseButton button, MouseButton buttons, KeyModifier modifiers)
{
    Web::MouseEvent event {};
    event.type = type;
    event.position = position.to_type<Web::DevicePixels>();
    event.screen_position = event.position;
    event.button = button;
    event.buttons = buttons;
    event.modifiers = modifiers;
    return event;
}

void ZweipunktWebView::handle_mouse(JsonObject const& object)
{
    auto kind = object.get_string("kind"sv).value_or({});
    auto modifiers = ZweipunktProtocol::modifiers_from_protocol(object.get_u32("modifiers"sv).value_or(0));

    auto viewport = viewport_size().to_type<int>();
    Gfx::IntPoint position {
        clamp(integer(object, "x"sv), 0, max(0, viewport.width() - 1)),
        clamp(integer(object, "y"sv), 0, max(0, viewport.height() - 1)),
    };

    auto button = MouseButton::None;
    if (auto name = object.get_string("button"sv); name.has_value())
        button = ZweipunktProtocol::mouse_button_from_name(*name).value_or(MouseButton::None);

    // The client says which buttons are held after the event. For one that does not, the presses and releases count.
    auto held_buttons = object.get_array("buttons"sv);
    if (held_buttons.has_value()) {
        m_held_mouse_buttons = MouseButton::None;
        held_buttons->for_each([&](JsonValue const& name) {
            if (name.is_string())
                m_held_mouse_buttons |= ZweipunktProtocol::mouse_button_from_name(name.as_string()).value_or(MouseButton::None);
        });
    }

    if (kind == "move"sv) {
        enqueue_input_event(mouse_event(Web::MouseEvent::Type::MouseMove, position, MouseButton::None, m_held_mouse_buttons, modifiers));
    } else if (kind == "down"sv) {
        if (button == MouseButton::None) {
            send_error("mouse down needs a button"sv);
            return;
        }
        if (!held_buttons.has_value())
            m_held_mouse_buttons |= button;
        m_click_count = clamp(integer(object, "clicks"sv, 1), 1, 3);
        auto event = mouse_event(Web::MouseEvent::Type::MouseDown, position, button, m_held_mouse_buttons, modifiers);
        event.click_count = m_click_count;
        enqueue_input_event(move(event));
    } else if (kind == "up"sv) {
        if (button == MouseButton::None) {
            send_error("mouse up needs a button"sv);
            return;
        }
        if (!held_buttons.has_value())
            m_held_mouse_buttons &= ~button;
        auto event = mouse_event(Web::MouseEvent::Type::MouseUp, position, button, m_held_mouse_buttons, modifiers);
        event.click_count = clamp(integer(object, "clicks"sv, m_click_count), 1, 3);
        enqueue_input_event(move(event));
    } else if (kind == "wheel"sv) {
        auto precision = object.get_bool("precise"sv).value_or(false) ? Web::WheelDeltaPrecision::Precise : Web::WheelDeltaPrecision::Discrete;
        auto delta_x = number(object, "dx"sv).value_or(0);
        auto delta_y = number(object, "dy"sv).value_or(0);
        if (!isfinite(delta_x) || !isfinite(delta_y) || fabs(delta_x) > maximum_wheel_delta || fabs(delta_y) > maximum_wheel_delta) {
            send_error("wheel deltas are out of range"sv);
            return;
        }
        auto event = mouse_event(Web::MouseEvent::Type::MouseWheel, position, MouseButton::None, m_held_mouse_buttons, modifiers);
        event.wheel_delta_x = delta_x;
        event.wheel_delta_y = delta_y;
        event.wheel_tick_120ths_x = Web::wheel_tick_120ths_from_pixel_delta(event.wheel_delta_x, precision);
        event.wheel_tick_120ths_y = Web::wheel_tick_120ths_from_pixel_delta(event.wheel_delta_y, precision);
        event.wheel_delta_precision = precision;
        enqueue_input_event(move(event));
    } else if (kind == "leave"sv) {
        enqueue_input_event(mouse_event(Web::MouseEvent::Type::MouseLeave, {}, MouseButton::None, MouseButton::None, modifiers));
    } else {
        send_error("mouse needs kind down, up, move, wheel or leave"sv);
    }
}

static Web::KeyEvent key_event(Web::KeyEvent::Type type, KeyCode key, u32 code_point, KeyModifier modifiers, bool repeat = false)
{
    auto is_down = type == Web::KeyEvent::Type::KeyDown;
    auto is_shortcut = (modifiers & (KeyModifier::Mod_Ctrl | KeyModifier::Mod_Super)) != 0;

    Web::KeyEvent event {};
    event.type = type;
    event.key = key;
    event.modifiers = modifiers;
    event.code_point = code_point;
    event.repeat = is_down && repeat;
    event.should_insert_text = is_down && code_point != 0 && !is_shortcut;
    return event;
}

void ZweipunktWebView::handle_key(JsonObject const& object)
{
    auto kind = object.get_string("kind"sv).value_or({});
    if (kind != "down"sv && kind != "up"sv) {
        send_error("key needs kind down or up"sv);
        return;
    }
    auto is_down = kind == "down"sv;

    auto key = KeyCode::Key_Invalid;
    if (auto name = object.get_string("key"sv); name.has_value()) {
        if (auto key_code = ZweipunktProtocol::key_code_from_name(*name); key_code.has_value())
            key = *key_code;
        else
            dbgln("zweipunkt: view {}: unknown key name '{}'", m_id, *name);
    }

    u32 code_point = 0;
    if (object.has("code_point"sv)) {
        auto requested = number(object, "code_point"sv);
        if (!requested.has_value() || !(*requested >= 0 && *requested <= 0x10ffff) || *requested != trunc(*requested) || (*requested >= 0xd800 && *requested <= 0xdfff)) {
            send_error("code_point is not a Unicode scalar value"sv);
            return;
        }
        code_point = static_cast<u32>(*requested);
    }

    auto modifiers = ZweipunktProtocol::modifiers_from_protocol(object.get_u32("modifiers"sv).value_or(0));
    enqueue_input_event(key_event(is_down ? Web::KeyEvent::Type::KeyDown : Web::KeyEvent::Type::KeyUp, key, code_point, modifiers, object.get_bool("repeat"sv).value_or(false)));
}

// A step with a request is answered once the page that it leads to is there, as a click is.
void ZweipunktWebView::handle_history(JsonObject const& object)
{
    auto request = echoed(object, "request"sv);
    auto delta = integer(object, "delta"sv);
    if (delta < -maximum_history_delta || delta > maximum_history_delta) {
        send_error("history delta is out of range"sv, move(request));
        return;
    }
    if (request.is_null()) {
        if (delta != 0)
            traverse_the_history_by_delta(delta);
        return;
    }
    if (delta == 0) {
        send_error("history needs a delta that is not 0"sv, move(request));
        return;
    }
    auto wait = ZweipunktProtocol::element_request_from("history"sv, object);
    if (wait.is_error()) {
        send_error(wait.error().string_literal(), move(request));
        return;
    }
    auto const& history = traversable().session_history();
    auto steps = history.used_steps();
    auto step = static_cast<i64>(steps.find_first_index(history.current_step()).value_or(0)) + delta;
    if (step < 0 || step >= static_cast<i64>(steps.size())) {
        send_error(wire_formatted("the history has no page {} {}", abs(delta), delta < 0 ? "back"sv : "forward"sv), move(request));
        return;
    }

    auto id = add_element_request(move(request), "history"sv, wait.release_value(), {});
    auto& element = m_element_requests.find(id)->value;
    element.loads_before = m_loads_begun;
    element.requests_before = m_network_request_count;
    element.awaits_load = true;
    element.settles_again = true;
    traverse_the_history_by_delta(delta);
    ask_about_element(id);
}

void ZweipunktWebView::handle_load(JsonObject const& object)
{
    auto text = object.get_string("url"sv);
    if (!text.has_value()) {
        send_error("load needs url"sv, echoed(object, "request"sv));
        return;
    }

    auto url = sanitize_url(*text, Application::settings().search_engine_settings().engine);
    if (!url.has_value()) {
        send_error(wire_formatted("not a URL: {}", *text), echoed(object, "request"sv));
        return;
    }
    load_from_browser_ui(*url);
    confirm_command(object);
}

void ZweipunktWebView::handle_find(JsonObject const& object)
{
    m_find_query = object.get_string("query"sv).value_or({});
    if (m_find_query.is_empty()) {
        find_in_page_end();
        return;
    }

    auto case_sensitivity = object.get_bool("case_sensitive"sv).value_or(false) ? CaseSensitivity::CaseSensitive : CaseSensitivity::CaseInsensitive;
    find_in_page(Utf16String::from_utf8(m_find_query), case_sensitivity);
}

void ZweipunktWebView::handle_edit(JsonObject const& object)
{
    auto operation = object.get_string("op"sv).value_or({});
    if (operation == "select_all"sv) {
        select_all();
    } else if (operation == "undo"sv) {
        undo();
    } else if (operation == "redo"sv) {
        redo();
    } else if (operation == "cut"sv) {
        // NB: The page puts the text it cut on the clipboard, which insert_clipboard_item() sends the client.
        cut_selection();
    } else {
        send_error("edit needs op select_all, cut, undo or redo"sv);
    }
}

void ZweipunktWebView::handle_paste(JsonObject const& object)
{
    auto text = object.get_string("text"sv);
    if (!text.has_value()) {
        send_error("paste needs text"sv);
        return;
    }

    Web::Clipboard::SystemClipboardItem item;
    item.system_clipboard_representations.append({ "text/plain"_string, text->to_byte_string() });
    Application::the().insert_clipboard_item(move(item));
    paste_from_clipboard(Web::Clipboard::PasteMode::PlainTextOnly);
}

void ZweipunktWebView::handle_request_selection(JsonObject const& object)
{
    auto id = add_pending_request(PendingRequestKind::Selection, echoed(object, "request"sv), AK::Duration::from_milliseconds(ZweipunktProtocol::default_eval_timeout_in_milliseconds), "the page gave no selection"sv);
    if (!id.has_value())
        return;
    selected_text()
        ->when_resolved([weak_this = make_weak_ptr<ZweipunktWebView>(), id = *id](ByteString const& text) {
            auto pending = weak_this ? weak_this->m_pending_requests.take(id) : OptionalNone {};
            if (!pending.has_value())
                return;
            auto selection = weak_this->message("selection"sv);
            selection.set("request"sv, pending->request);
            selection.set("text"sv, wire_text(text));
            weak_this->send(selection);
        })
        .when_rejected([weak_this = make_weak_ptr<ZweipunktWebView>(), id = *id](Error const& error) {
            if (auto pending = weak_this ? weak_this->m_pending_requests.take(id) : OptionalNone {}; pending.has_value())
                weak_this->send_error(wire_formatted("there is no selection: {}", error), pending->request);
        });
}

Optional<u64> ZweipunktWebView::add_pending_request(PendingRequestKind kind, JsonValue request, AK::Duration timeout, StringView timeout_text)
{
    if (!page().is_open()) {
        send_error("the page crashed"sv, move(request));
        return {};
    }
    auto id = m_server.next_request_id();
    auto timer = Core::Timer::create_single_shot(timeout, [weak_this = make_weak_ptr<ZweipunktWebView>(), id, timeout_text, milliseconds = timeout.to_milliseconds()] {
        if (auto pending = weak_this ? weak_this->m_pending_requests.take(id) : OptionalNone {}; pending.has_value())
            weak_this->send_error(wire_formatted("{} within {} ms", timeout_text, milliseconds), pending->request);
    });
    timer->start();
    m_pending_requests.set(id, PendingRequest { kind, move(request), page(), move(timer) });
    return id;
}

Optional<ZweipunktWebView::PendingRequest> ZweipunktWebView::take_pending_request(PendingRequestKind kind, WebContentPage const& page, u64 request_id)
{
    auto found = m_pending_requests.find(request_id);
    if (found == m_pending_requests.end() || found->value.page.ptr() != &page || found->value.kind != kind)
        return {};
    return m_pending_requests.take(request_id);
}

void ZweipunktWebView::handle_eval(JsonObject const& object)
{
    auto request = echoed(object, "request"sv);
    auto eval = ZweipunktProtocol::eval_from(object);
    if (request.is_null() || eval.is_error()) {
        send_error(request.is_null() ? "eval needs a request"sv : eval.error().string_literal(), request);
        return;
    }
    // NB: A page that shows a dialog runs no script.
    if (ZweipunktServer::control_connection_of(request).has_value() && dialog_that_holds_the_page_up().has_value()) {
        send_error(dialog_in_the_way, move(request));
        return;
    }
    auto id = add_pending_request(PendingRequestKind::Eval, move(request), eval.value().timeout, "the script gave no value"sv);
    if (id.has_value())
        page().async_evaluate_script(*id, eval.value().source, eval.value().print, ZweipunktProtocol::maximum_eval_value_bytes);
}

void ZweipunktWebView::did_evaluate_script(WebContentPage& page, u64 request_id, bool threw, String const& json_or_message)
{
    auto pending = take_pending_request(PendingRequestKind::Eval, page, request_id);
    if (!pending.has_value())
        return;
    auto request = move(pending->request);

    if (threw) {
        send_error(json_or_message, move(request));
        return;
    }
    auto value = ZweipunktProtocol::eval_value_from_json(json_or_message);
    if (value.is_error()) {
        send_error(wire_formatted("the value cannot be sent: {}", value.error()), move(request));
        return;
    }
    auto result = message("eval_result"sv);
    result.set("request"sv, move(request));
    result.set("value"sv, value.release_value());
    send(result);
}

void ZweipunktWebView::handle_complete(JsonObject const& object)
{
    auto request = echoed(object, "request"sv);
    auto source = object.get_string("source"sv);
    auto timeout = ZweipunktProtocol::timeout_from(object);
    if (request.is_null()) {
        send_error("complete needs a request"sv, request);
        return;
    }
    if (!source.has_value()) {
        send_error("complete needs a source"sv, request);
        return;
    }
    if (timeout.is_error()) {
        send_error(timeout.error().string_literal(), request);
        return;
    }
    auto id = add_pending_request(PendingRequestKind::Completion, move(request), timeout.value(), "the page gave no completions"sv);
    if (!id.has_value())
        return;
    complete_js_console_input(*source, [weak_this = make_weak_ptr<ZweipunktWebView>(), id = *id](ErrorOr<DevTools::DevToolsDelegate::ConsoleInputCompletion> completion) {
        auto pending = weak_this ? weak_this->m_pending_requests.take(id) : OptionalNone {};
        if (!pending.has_value())
            return;
        pending->timeout->stop();
        JsonArray matches;
        String prefix;
        if (!completion.is_error() && completion.value().matches.has_value()) {
            for (auto const& match : *completion.value().matches)
                matches.must_append(wire_text(match));
            prefix = wire_text(completion.value().match_prop);
        }
        auto completions = weak_this->message("completions"sv);
        completions.set("request"sv, move(pending->request));
        completions.set("matches"sv, move(matches));
        completions.set("prefix"sv, move(prefix));
        weak_this->send(completions);
    });
}

void ZweipunktWebView::keep_console_message(ConsoleMessage kept)
{
    ++m_console_message_count;
    if (kept.level == "error"sv)
        ++m_console_error_count;
    m_console_bytes += kept.size();
    m_console_messages.append(move(kept));
    while (m_console_messages.size() > maximum_kept_console_messages || m_console_bytes > maximum_kept_console_bytes)
        m_console_bytes -= m_console_messages.take_first().size();

    // NB: While no client knows the view, the messages wait for the next one.
    if (m_console_enabled && m_client_knows_view) {
        send_to_client(m_console_messages.last());
        m_console_messages_sent_to_client = m_console_message_count;
    }
}

// The page of another process numbers its requests anew. None of its requests has been seen when it comes to display
// the view.
void ZweipunktWebView::forget_requests_of_another_page()
{
    if (m_page_of_requests == &page())
        return;
    m_page_of_requests = &page();
    m_page_requests.clear();
    m_network_requests_under_way.clear();
    m_requests_failed_ahead.clear();
}

void ZweipunktWebView::keep_failed_request(PageRequest const& request, StringView how)
{
    // NB: An element asks again for what the parser asked for ahead of it and did not get, unless the cache of the page
    //     has that answer, and asks itself while the parser's request is on its way. The two requests fail as one.
    if (request.asked_ahead) {
        if (m_requests_failed_ahead.size() >= maximum_known_page_requests)
            m_requests_failed_ahead.take_first();
        m_requests_failed_ahead.set(request.text);
    } else if (m_requests_failed_ahead.remove(request.text)) {
        return;
    } else {
        m_page_requests.remove_all_matching([&](auto, auto const& other) { return other.asked_ahead && other.text == request.text; });
    }

    ConsoleMessage kept;
    kept.level = "error"sv;
    kept.text = wire_formatted("{} {}", request.text, how);
    kept.time = UnixDateTime::now();
    kept.url = console_url(url());
    keep_console_message(move(kept));
}

void ZweipunktWebView::send_to_client(ConsoleMessage const& kept)
{
    auto console = message("console"sv);
    console.set("level"sv, kept.level);
    console.set("text"sv, kept.text);
    send(console);
}

// The client gets every message once: those that came while it did not take them when it next does.
void ZweipunktWebView::send_kept_console_messages_to_client()
{
    auto number = m_console_message_count - m_console_messages.size();
    for (auto const& kept : m_console_messages) {
        if (++number > m_console_messages_sent_to_client)
            send_to_client(kept);
    }
    m_console_messages_sent_to_client = m_console_message_count;
}

void ZweipunktWebView::handle_request_console(JsonObject const& object)
{
    auto request = echoed(object, "request"sv);
    auto since = object.get_u64("since"sv);
    auto limit = object.get_u64("limit"sv);
    if (request.is_null()) {
        send_error("request_console needs a request"sv);
        return;
    }
    if ((object.has("since"sv) && !since.has_value()) || (object.has("limit"sv) && limit.value_or(0) < 1)) {
        send_error("request_console needs whole numbers for since and limit, and a limit of at least 1"sv, request);
        return;
    }

    // NB: The messages are numbered from 1 in the order they came, and the last one kept is the last one that came.
    auto before_kept = m_console_message_count - m_console_messages.size();
    auto total = m_console_message_count - clamp(since.value_or(0), before_kept, m_console_message_count);
    auto to_skip = m_console_messages.size() - min(total, limit.value_or(default_console_messages_limit));

    // NB: Most messages are of the page that the view shows, whose URL the reader has.
    auto url_of_view = console_url(displayed_url());
    JsonArray messages;
    for (auto const& kept : m_console_messages) {
        if (to_skip > 0) {
            --to_skip;
            continue;
        }
        JsonObject entry;
        entry.set("level"sv, kept.level);
        entry.set("text"sv, kept.text);
        entry.set("time"sv, kept.time.milliseconds_since_epoch());
        if (kept.url != url_of_view)
            entry.set("url"sv, kept.url);
        if (kept.file.has_value())
            entry.set("file"sv, *kept.file);
        if (kept.line.has_value())
            entry.set("line"sv, *kept.line);
        if (kept.column.has_value())
            entry.set("column"sv, *kept.column);
        messages.must_append(move(entry));
    }

    auto answer = message("console_messages"sv);
    answer.set("request"sv, move(request));
    answer.set("messages"sv, move(messages));
    answer.set("next"sv, m_console_message_count);
    answer.set("total"sv, total);
    answer.set("dropped"sv, before_kept - min(before_kept, since.value_or(0)));
    send(answer);
}

void ZweipunktWebView::set_owner(Optional<String> owner)
{
    m_owner = move(owner);
    if (m_owner.has_value()) {
        page().async_set_reports_network_response_bodies(true);
        update_visibility();
    }
}

void ZweipunktWebView::prepare_page_for_navigable(WebContentPage& page)
{
    ViewImplementation::prepare_page_for_navigable(page);
    // The bodies of the responses to the requests of a view with an owner are kept.
    if (m_owner.has_value())
        page.async_set_reports_network_response_bodies(true);
}

static size_t bytes_of(Vector<HTTP::Header> const& headers)
{
    size_t bytes = 0;
    for (auto const& header : headers)
        bytes += header.name.length() + header.value.length() + bytes_for_a_network_header;
    return bytes;
}

size_t ZweipunktWebView::NetworkRequest::bytes() const
{
    auto bytes_of_text = [](Optional<String> const& text) { return text.map([](auto const& text) { return text.byte_count(); }).value_or(0); };
    return method.byte_count() + url.byte_count() + page.byte_count() + bytes_of_text(initiator) + bytes_of_text(reason) + bytes_of_text(mime) + bytes_of_text(error)
        + bytes_of(request_headers) + bytes_of(response_headers) + request_body.size() + body.size();
}

void ZweipunktWebView::NetworkRequest::drop_content()
{
    keeps_content = false;
    request_headers.clear();
    response_headers.clear();
    request_body.clear();
    body.clear();
    request_body_is_cut = false;
    body_is_cut = false;
}

// The headers that are kept: the first ones, as far as they fit.
static Vector<HTTP::Header> kept_headers(Vector<HTTP::Header> const& headers)
{
    Vector<HTTP::Header> kept;
    size_t bytes = 0;
    for (auto const& header : headers) {
        bytes += header.name.length() + header.value.length() + bytes_for_a_network_header;
        if (bytes > maximum_network_header_bytes)
            break;
        kept.append(header);
    }
    return kept;
}

// Whether the body has room for all of the bytes. It takes those that it has room for.
static bool append_to_body(ByteBuffer& body, ReadonlyBytes bytes)
{
    auto kept = bytes.trim(maximum_network_body_bytes - body.size());
    return !body.try_append(kept).is_error() && kept.size() == bytes.size();
}

void ZweipunktWebView::did_start_network_request(u64 request_id, URL::URL const& url, ByteString const& method, Vector<HTTP::Header> const& headers, ReadonlyBytes body, Optional<String> const& initiator)
{
    NetworkRequest request;
    request.method = ZweipunktProtocol::wire_text(method, 64);
    request.url = console_url(url);
    request.initiator = initiator.map([](auto const& initiator) { return ZweipunktProtocol::wire_text(initiator, 64); });
    request.time = UnixDateTime::now();
    request.page = console_url(this->url());
    request.keeps_content = m_owner.has_value();
    if (request.keeps_content) {
        request.request_headers = kept_headers(headers);
        request.request_body_is_cut = !append_to_body(request.request_body, body);
    }
    m_network_bytes += request.bytes();
    m_network_requests.set(++m_network_request_count, move(request));
    // NB: A request that the page gives up, as with abort() or by going to another page, has no end.
    if (m_network_requests_under_way.size() >= maximum_kept_network_requests)
        m_network_requests_under_way.take_first();
    m_network_requests_under_way.set(request_id, m_network_request_count);
    change_network_request(request_id, [](auto&) { });
}

void ZweipunktWebView::change_network_request(u64 request_id, Function<void(NetworkRequest&)> const& change)
{
    auto number = m_network_requests_under_way.get(request_id);
    auto request = number.has_value() ? m_network_requests.get(*number) : OptionalNone {};
    if (!request.has_value())
        return;
    m_network_bytes -= request->bytes();
    change(*request);
    m_network_bytes += request->bytes();

    while (m_network_requests.size() > maximum_kept_network_requests)
        m_network_bytes -= m_network_requests.take_first().bytes();
    // The headers and bodies of the oldest requests make room for those of the latest ones.
    for (auto& [kept_number, kept] : m_network_requests) {
        if (m_network_bytes <= maximum_kept_network_bytes)
            break;
        m_network_bytes -= kept.bytes();
        kept.drop_content();
        m_network_bytes += kept.bytes();
    }
}

void ZweipunktWebView::did_receive_network_response(u64 request_id, u32 status, Optional<String> const& reason, Vector<HTTP::Header> const& headers, Requests::CacheState cache_state)
{
    change_network_request(request_id, [&](NetworkRequest& request) {
        request.status = status;
        request.reason = reason.map([](auto const& reason) { return ZweipunktProtocol::wire_text(reason, 256); });
        request.cache_state = cache_state;
        request.mime = {};
        for (auto const& header : headers) {
            if (!header.name.equals_ignoring_ascii_case("Content-Type"sv))
                continue;
            auto type = header.value.view().find(';').map([&](auto end) { return header.value.substring_view(0, end); }).value_or(header.value).trim_whitespace();
            if (!type.is_empty())
                request.mime = ZweipunktProtocol::wire_text(type, 128);
        }
        // NB: The first bytes of the body can come before the headers.
        if (request.keeps_content)
            request.response_headers = kept_headers(headers);
    });
}

void ZweipunktWebView::did_receive_network_response_body(u64 request_id, ReadonlyBytes bytes)
{
    change_network_request(request_id, [&](NetworkRequest& request) {
        if (request.keeps_content && !append_to_body(request.body, bytes))
            request.body_is_cut = true;
    });
}

void ZweipunktWebView::did_end_network_request(u64 request_id, u64 size, Optional<Requests::NetworkError> const& error)
{
    change_network_request(request_id, [&](NetworkRequest& request) {
        request.is_over = true;
        request.size = size;
        request.duration = (MonotonicTime::now() - request.began).to_milliseconds();
        request.error = error.map([](auto error) { return MUST(String::from_utf8(Requests::network_error_to_string(error))); });
    });
    if (m_network_requests_under_way.remove(request_id))
        m_network_request_ended = MonotonicTime::now();
}

// A body is text when it is UTF-8, of which a body that is not whole may lack the end of a character.
static void set_body(JsonObject& entry, StringView key, StringView key_of_base64, ReadonlyBytes body, bool is_whole)
{
    if (body.is_empty())
        return;
    for (size_t lost = 0; lost <= (is_whole ? 0u : 3u) && lost < body.size(); ++lost) {
        if (auto text = String::from_utf8(StringView { body.trim(body.size() - lost) }); !text.is_error()) {
            entry.set(key, text.release_value());
            return;
        }
    }
    entry.set(key_of_base64, MUST(encode_base64(body)));
}

static JsonArray headers_for_wire(Vector<HTTP::Header> const& headers)
{
    JsonArray array;
    for (auto const& header : headers) {
        JsonArray pair;
        pair.must_append(ZweipunktProtocol::wire_text(header.name, maximum_network_header_bytes));
        pair.must_append(ZweipunktProtocol::wire_text(header.value, maximum_network_header_bytes));
        array.must_append(move(pair));
    }
    return array;
}

JsonObject ZweipunktWebView::network_request_entry(u64 number, NetworkRequest const& request, String const& url_of_view) const
{
    JsonObject entry;
    entry.set("id"sv, number);
    entry.set("method"sv, request.method);
    entry.set("url"sv, request.url);
    if (request.initiator.has_value())
        entry.set("initiator"sv, *request.initiator);
    entry.set("time"sv, request.time.milliseconds_since_epoch());
    if (request.page != url_of_view)
        entry.set("page"sv, request.page);
    if (request.status.has_value())
        entry.set("status"sv, *request.status);
    if (request.mime.has_value())
        entry.set("mime"sv, *request.mime);
    if (request.cache_state != Requests::CacheState::NotCached)
        entry.set("cache"sv, request.cache_state == Requests::CacheState::Local ? "local"sv : "validated"sv);
    if (!request.is_over) {
        entry.set("pending"sv, true);
        return entry;
    }
    entry.set("size"sv, request.size);
    entry.set("duration"sv, request.duration);
    if (request.error.has_value())
        entry.set("error"sv, *request.error);
    return entry;
}

void ZweipunktWebView::handle_request_network(JsonObject const& object)
{
    auto request = echoed(object, "request"sv);
    auto id = object.get_u64("id"sv);
    auto since = object.get_u64("since"sv);
    auto limit = object.get_u64("limit"sv);
    if (request.is_null()) {
        send_error("request_network needs a request"sv);
        return;
    }
    auto is_malformed = object.has("id"sv)
        ? !id.has_value() || object.has("since"sv) || object.has("limit"sv)
        : (object.has("since"sv) && !since.has_value()) || (object.has("limit"sv) && limit.value_or(0) < 1);
    if (is_malformed) {
        send_error("request_network needs a whole number for id, or whole numbers for since and limit, and a limit of at least 1"sv, request);
        return;
    }
    auto url_of_view = console_url(displayed_url());

    // One request is told with its headers and bodies, where they are kept.
    if (id.has_value()) {
        auto kept = m_network_requests.get(*id);
        if (!kept.has_value()) {
            if (*id == 0 || *id > m_network_request_count)
                send_error(wire_formatted("the view has had no request {}", *id), request);
            else
                send_error(wire_formatted("request {} is no longer kept", *id), request);
            return;
        }
        auto entry = network_request_entry(*id, *kept, url_of_view);
        if (kept->reason.has_value() && !kept->reason->is_empty())
            entry.set("reason"sv, *kept->reason);
        if (kept->keeps_content) {
            entry.set("request_headers"sv, headers_for_wire(kept->request_headers));
            set_body(entry, "request_body"sv, "request_body_base64"sv, kept->request_body, !kept->request_body_is_cut);
            if (kept->request_body_is_cut)
                entry.set("request_body_cut"sv, true);
            if (kept->status.has_value())
                entry.set("response_headers"sv, headers_for_wire(kept->response_headers));
            set_body(entry, "body"sv, "body_base64"sv, kept->body, kept->is_over && !kept->body_is_cut);
            if (kept->body_is_cut)
                entry.set("body_cut"sv, true);
        }
        JsonArray requests;
        requests.must_append(move(entry));
        auto answer = message("network_requests"sv);
        answer.set("request"sv, move(request));
        answer.set("requests"sv, move(requests));
        answer.set("next"sv, m_network_request_count);
        answer.set("total"sv, 1);
        answer.set("dropped"sv, 0);
        send(answer);
        return;
    }

    // NB: The requests are numbered from 1 in the order they began, and the last one kept is the last one that began.
    auto before_kept = m_network_request_count - m_network_requests.size();
    auto total = m_network_request_count - clamp(since.value_or(0), before_kept, m_network_request_count);
    auto to_skip = m_network_requests.size() - min(total, limit.value_or(default_network_requests_limit));
    JsonArray requests;
    for (auto const& [number, kept] : m_network_requests) {
        if (to_skip > 0) {
            --to_skip;
            continue;
        }
        requests.must_append(network_request_entry(number, kept, url_of_view));
    }

    auto answer = message("network_requests"sv);
    answer.set("request"sv, move(request));
    answer.set("requests"sv, move(requests));
    answer.set("next"sv, m_network_request_count);
    answer.set("total"sv, total);
    answer.set("dropped"sv, before_kept - min(before_kept, since.value_or(0)));
    send(answer);
}

void ZweipunktWebView::handle_request_source(JsonObject const& object)
{
    auto request = echoed(object, "request"sv);
    auto timeout = ZweipunktProtocol::timeout_from(object);
    if (request.is_null() || timeout.is_error()) {
        send_error(request.is_null() ? "request_source needs a request"sv : timeout.error().string_literal(), request);
        return;
    }
    auto id = add_pending_request(PendingRequestKind::Source, move(request), timeout.value(), "the page gave no source"sv);
    if (id.has_value())
        page().async_get_document_source(*id, ZweipunktProtocol::maximum_source_bytes);
}

void ZweipunktWebView::did_get_document_source(WebContentPage& page, u64 request_id, bool failed, String const& source_or_message)
{
    auto pending = take_pending_request(PendingRequestKind::Source, page, request_id);
    if (!pending.has_value())
        return;
    if (failed) {
        send_error(source_or_message, move(pending->request));
        return;
    }
    auto source = message("source"sv);
    source.set("request"sv, pending->request);
    source.set("text"sv, source_or_message);
    // NB: Control characters take six bytes each in JSON.
    if (ZweipunktProtocol::encode_control_record(source).is_error()) {
        send_error("the source is too long"sv, move(pending->request));
        return;
    }
    send(source);
}

void ZweipunktWebView::handle_screenshot(JsonObject const& object)
{
    auto kind = object.get_string("kind"sv).value_or("visible"_string);
    if (kind == "element"sv) {
        handle_element_request("screenshot"sv, object);
        return;
    }
    PendingScreenshot screenshot {
        .request = echoed(object, "request"sv),
        .path = object.get_string("path"sv).map([](auto const& path) { return path.to_byte_string(); }),
        .page = page(),
    };

    if (kind != "visible"sv && kind != "full"sv) {
        send_error("screenshot needs kind visible, full or element"sv, screenshot.request);
        return;
    }

    if (kind == "visible"sv) {
        // NB: The frame that a hidden view had last can be older than its page.
        auto frame = is_visible_to_client() ? backing_stores().displayed_frame() : OptionalNone {};
        auto bitmap = frame.has_value() && frame->shared_image_buffer ? frame->shared_image_buffer->bitmap_if_present() : nullptr;
        if (bitmap) {
            screenshot.visible_size = frame->size;
            save_screenshot(screenshot, *bitmap);
            return;
        }
        screenshot.visible_size = m_viewport_size.to_type<int>();
    }

    // NB: A page that shows a dialog paints nothing.
    if (ZweipunktServer::control_connection_of(screenshot.request).has_value() && dialog_that_holds_the_page_up().has_value()) {
        send_error(dialog_in_the_way, screenshot.request);
        return;
    }
    if (m_pending_screenshot.has_value()) {
        send_error("a screenshot is already being taken"sv, screenshot.request);
        return;
    }
    if (!page().is_open()) {
        send_error("the page crashed"sv, screenshot.request);
        return;
    }

    set_pending_screenshot(move(screenshot));
    page().async_take_document_screenshot(request_screenshot_of_page(), kind == "visible"sv);
}

void ZweipunktWebView::set_pending_screenshot(PendingScreenshot screenshot)
{
    m_pending_screenshot = move(screenshot);
    update_visibility();
}

Optional<ZweipunktWebView::PendingScreenshot> ZweipunktWebView::take_pending_screenshot()
{
    // NB: A picture that still comes is not the one of the next screenshot.
    if (auto request_id = exchange(m_pending_screenshot_request_id, {}); request_id.has_value())
        Application::the().cancel_screenshot(*request_id);
    auto screenshot = move(m_pending_screenshot);
    update_visibility();
    return screenshot;
}

void ZweipunktWebView::fail_pending_screenshot(StringView text)
{
    if (auto screenshot = take_pending_screenshot(); screenshot.has_value())
        send_error(wire_formatted("cannot take a screenshot: {}", text), move(screenshot->request));
}

void ZweipunktWebView::did_receive_screenshot(Badge<ViewImplementation>, Gfx::ShareableBitmap const& screenshot)
{
    did_take_screenshot(screenshot);
}

Compositing::ScreenshotRequestId ZweipunktWebView::request_screenshot_of(WebContentPage& page)
{
    auto request_id = Application::the().request_screenshot(page, [weak_this = make_weak_ptr<ZweipunktWebView>()](Optional<Gfx::ShareableBitmap> screenshot) {
        if (!weak_this)
            return;
        weak_this->m_pending_screenshot_request_id.clear();
        weak_this->did_take_screenshot(screenshot.value_or({}));
    });
    m_pending_screenshot_request_id = request_id;
    return request_id;
}

void ZweipunktWebView::did_take_screenshot(Gfx::ShareableBitmap const& screenshot)
{
    // NB: A crash or another page in the view ends the request before its answer.
    if (!m_pending_screenshot.has_value())
        return;
    auto pending = take_pending_screenshot().release_value();

    if (!screenshot.is_valid()) {
        send_error(pending.of_element ? "cannot take a screenshot of the element"sv : "cannot take a screenshot of the page"sv, pending.request);
        return;
    }
    save_screenshot(pending, *screenshot.bitmap());
}

void ZweipunktWebView::save_screenshot(PendingScreenshot const& screenshot, Gfx::Bitmap const& bitmap)
{
    auto save = [&]() -> ErrorOr<ByteString> {
        // NB: A backing store can be larger than the frame presented in it, and holds older frames outside of it. A page
        //     that is asked for its visible part paints on from there, in a bitmap of the size of the whole page.
        auto rect = Gfx::IntRect { {}, screenshot.visible_size.value_or(bitmap.size()) }.intersected(bitmap.rect());
        auto png = TRY(Gfx::PNGWriter::encode(rect == bitmap.rect() ? bitmap : *TRY(bitmap.cropped(rect))));
        ByteString default_name;
        if (!screenshot.path.has_value())
            default_name = ByteString::formatted("zweipunkt-{}-screenshot-{}", getpid(), m_server.next_screenshot_number());
        return write_private_file(screenshot.path, default_name, ".png"sv, png);
    };

    auto saved_path = save();
    if (saved_path.is_error()) {
        send_error(wire_formatted("cannot save a screenshot: {}", saved_path.error()), screenshot.request);
        return;
    }

    auto saved = message("screenshot_saved"sv);
    saved.set("request"sv, screenshot.request);
    saved.set("path"sv, wire_text(saved_path.value()));
    send(saved);
}

static constexpr auto hint_answer_timeout = AK::Duration::from_seconds(5);

ZweipunktWebView::HintSession* ZweipunktWebView::hint_session_named_by(JsonObject const& object)
{
    auto id = ZweipunktProtocol::hint_session_id(object.get("id"sv).value_or({}));
    if (!m_hint_session.has_value() || m_hint_session->id != id)
        return nullptr;
    return &*m_hint_session;
}

// The error names the session the refused message did, so that the client can end it.
void ZweipunktWebView::send_hint_error(StringView text, JsonValue id)
{
    auto error = message("error"sv);
    error.set("message"sv, wire_text(text));
    if (!id.is_null())
        error.set("id"sv, move(id));
    send(error);
}

void ZweipunktWebView::handle_hints(JsonObject const& object)
{
    auto id = ZweipunktProtocol::hint_session_id(object.get("id"sv).value_or({}));
    if (!id.has_value()) {
        send_hint_error("hints needs an id that is a non-negative integer below 2^53"sv, echoed(object, "id"sv));
        return;
    }
    auto alphabet = object.get_string("alphabet"sv);
    if (!alphabet.has_value() || !ZweipunktProtocol::is_valid_hint_alphabet(*alphabet)) {
        send_hint_error("hints needs an alphabet of 2 to 36 distinct characters of a-z and 0-9"sv, echoed(object, "id"sv));
        return;
    }

    end_hint_session(HintSessionEnd::Silently);

    auto serial = m_next_hint_session_serial++;
    auto timeout = Core::Timer::create_single_shot(hint_answer_timeout, [weak_this = make_weak_ptr<ZweipunktWebView>(), serial] {
        if (!weak_this || !weak_this->m_hint_session.has_value() || weak_this->m_hint_session->serial != serial || weak_this->m_hint_session->listed)
            return;
        dbgln("zweipunkt: view {}: a page did not answer a hints request in time", weak_this->m_id);
        weak_this->end_hint_session(HintSessionEnd::Cancelled);
    });
    m_hint_session = HintSession {
        .serial = serial,
        .id = *id,
        .alphabet = *alphabet,
        .collection_request = m_server.next_request_id(),
        .pages = {},
        .pages_to_answer = {},
        .answers = {},
        .targets = {},
        .labels = {},
        .listed = false,
        .prefix = {},
        .timeout = timeout,
        .grace = nullptr,
    };

    // Each process hosting a document of the tab finds what can be clicked in its documents.
    traversable().for_each_hosting_page([&](WebContentPage& page) {
        if (!page.is_open())
            return;
        m_hint_session->pages.append(page);
        m_hint_session->pages_to_answer.append(&page);
    });
    timeout->start();
    for (auto& page : m_hint_session->pages)
        page->async_hints_collect(m_hint_session->collection_request);
    if (m_hint_session->pages.is_empty())
        list_hints();
}

// The process hosting the top-level document is waited for; once it answered, the others get a short while more, and
// the frames of a process that has not answered by then add nothing.
static constexpr auto hint_answer_grace = AK::Duration::from_milliseconds(500);

void ZweipunktWebView::did_collect_hints(WebContentPage& page, u64 request_id, JsonValue const& result)
{
    if (!m_hint_session.has_value() || m_hint_session->collection_request != request_id || m_hint_session->listed)
        return;
    auto& session = *m_hint_session;
    auto index = session.pages_to_answer.find_first_index(&page);
    if (!index.has_value())
        return;
    session.pages_to_answer.remove(*index);

    auto host = session.pages.find_first_index_if([&](auto const& asked) { return asked.ptr() == &page; });
    if (auto answer = ZweipunktProtocol::parse_hint_answer(result); answer.is_error())
        dbgln("zweipunkt: view {}: a page answered a hints request with something unusable: {}", m_id, answer.error());
    else
        session.answers.append({ *host, answer.release_value() });

    if (session.pages_to_answer.is_empty()) {
        list_hints();
        return;
    }
    if (&page != traversable().page_hosting(traversable()).ptr() || session.grace)
        return;
    session.grace = Core::Timer::create_single_shot(hint_answer_grace, [weak_this = make_weak_ptr<ZweipunktWebView>(), serial = session.serial] {
        if (!weak_this || !weak_this->m_hint_session.has_value() || weak_this->m_hint_session->serial != serial || weak_this->m_hint_session->listed)
            return;
        dbgln("zweipunkt: view {}: listing hints without {} page(s) that did not answer", weak_this->m_id, weak_this->m_hint_session->pages_to_answer.size());
        weak_this->list_hints();
    });
    session.grace->start();
}

// What the processes found, as their documents and frames are in the tree the UI process knows.
void ZweipunktWebView::list_hints()
{
    auto& session = *m_hint_session;
    // NB: The timers may be the ones whose callback this is.
    for (auto* timer : { &session.timeout, &session.grace }) {
        if (*timer) {
            (*timer)->stop();
            Core::deferred_invoke([timer = move(*timer)] { });
        }
    }

    Vector<ZweipunktProtocol::HintNavigable> navigables;
    Function<void(CanonicalNavigable const&, Optional<size_t>)> describe = [&](CanonicalNavigable const& navigable, Optional<size_t> parent) {
        auto host_page = traversable().page_hosting(navigable);
        auto host = session.pages.find_first_index_if([&](auto const& page) { return page.ptr() == host_page.ptr(); });
        ZweipunktProtocol::HintNavigable described;
        described.id = navigable.id();
        described.parent = parent;
        described.host = host.value_or(NumericLimits<size_t>::max());
        described.remote = navigable.has_remote_host();
        described.local_root_offset = traversable().local_root_offset(navigable).to_type<int>();
        described.visible = navigable.viewport_intersection().to_type<int>();
        navigables.append(described);
        auto index = navigables.size() - 1;
        for (auto const& child : navigable.children())
            describe(*child, index);
    };
    describe(traversable(), {});

    auto list = ZweipunktProtocol::merge_hint_answers(session.answers, navigables, viewport_size().to_type<int>(), m_device_pixel_ratio * zoom_level());
    session.labels = ZweipunktProtocol::hint_labels(session.alphabet, list.items.size());

    JsonArray items;
    HashMap<WebContentPage*, JsonArray> labels_by_page;
    for (size_t index = 0; index < list.items.size(); ++index) {
        auto const& listed = list.items[index];
        auto& page = session.pages[listed.host];
        JsonObject object;
        object.set("index"sv, static_cast<u64>(index));
        object.set("label"sv, session.labels[index]);
        object.set("kind"sv, ZweipunktProtocol::hint_kind_name(listed.item.kind));
        object.set("text"sv, listed.item.text);
        object.set("url"sv, string_or_null(listed.item.url));
        object.set("x"sv, listed.item.x);
        object.set("y"sv, listed.item.y);
        object.set("width"sv, listed.item.width);
        object.set("height"sv, listed.item.height);
        items.must_append(move(object));
        session.targets.append({ page, Web::UniqueNodeID { listed.item.node } });

        JsonArray pair;
        pair.must_append(listed.item.node);
        pair.must_append(session.labels[index]);
        labels_by_page.ensure(page.ptr()).must_append(move(pair));
    }

    session.listed = true;
    send_hints_list(move(items), list.truncated);

    if (session.targets.is_empty()) {
        end_hint_session(HintSessionEnd::Silently);
        return;
    }
    for (auto& [page, labels] : labels_by_page) {
        if (!page->is_open())
            continue;
        page->async_hints_draw(labels);
        if (!session.prefix.is_empty())
            page->async_hints_narrow(session.prefix);
    }
}

void ZweipunktWebView::send_hints_list(JsonArray items, bool truncated)
{
    auto list = message("hints_list"sv);
    list.set("id"sv, m_hint_session->id);
    list.set("items"sv, move(items));
    list.set("truncated"sv, truncated);
    send(list);
}

void ZweipunktWebView::handle_hints_narrow(JsonObject const& object)
{
    auto* session = hint_session_named_by(object);
    if (!session) {
        send_hint_error("hints_narrow names no hint session of the view"sv, echoed(object, "id"sv));
        return;
    }
    // NB: Until the processes have answered, the labels are at most as long as those of the most items there can be.
    auto label_length = session->labels.is_empty()
        ? ZweipunktProtocol::hint_label_length(session->alphabet.bytes().size(), ZweipunktProtocol::maximum_hint_count)
        : session->labels.first().bytes().size();
    auto prefix = object.get_string("prefix"sv);
    if (!prefix.has_value() || !ZweipunktProtocol::is_valid_hint_prefix(*prefix, session->alphabet, label_length)) {
        send_hint_error("hints_narrow needs a prefix of characters of the alphabet, no longer than the labels"sv, echoed(object, "id"sv));
        return;
    }

    session->prefix = *prefix;
    // NB: Labels that are yet to be drawn are drawn narrowed.
    if (!session->listed)
        return;
    HashTable<WebContentPage*> narrowed;
    for (auto& target : session->targets) {
        if (narrowed.set(target.page.ptr()) == HashSetResult::InsertedNewEntry && target.page->is_open())
            target.page->async_hints_narrow(session->prefix);
    }
}

void ZweipunktWebView::handle_hints_end(JsonObject const& object)
{
    auto* session = hint_session_named_by(object);
    if (!session) {
        send_hint_error("hints_end names no hint session of the view"sv, echoed(object, "id"sv));
        return;
    }

    Optional<size_t> index;
    if (session->listed)
        index = ZweipunktProtocol::hint_activation_index(object.get("activate"sv).value_or({}), session->targets.size());
    end_hint_session(HintSessionEnd::Silently, index);
}

void ZweipunktWebView::end_hint_session(HintSessionEnd how, Optional<size_t> activate)
{
    if (!m_hint_session.has_value())
        return;
    auto session = m_hint_session.release_value();
    for (auto* timer : { &session.timeout, &session.grace }) {
        if (*timer) {
            (*timer)->stop();
            // NB: The timer may be the one whose callback this is.
            Core::deferred_invoke([timer = move(*timer)] { });
        }
    }

    if (how == HintSessionEnd::Cancelled) {
        auto cancelled = message("hints_cancelled"sv);
        cancelled.set("id"sv, session.id);
        send(cancelled);
    }

    // NB: A process handles what it is sent in order, so it prepares the activation before it forgets the labels.
    if (activate.has_value()) {
        auto& target = session.targets[*activate];
        if (target.page->is_open()) {
            auto request = m_server.next_request_id();
            auto now = MonotonicTime::now();
            m_hint_activations.remove_all_matching([&](auto const&, auto const& activation) { return activation.deadline < now; });
            m_hint_activations.set(request, { session.id, target.page, target.node, now + hint_answer_timeout });
            target.page->async_hints_activate(request, target.node);
        }
    }
    for (auto& page : session.pages) {
        if (page->is_open())
            page->async_hints_clear();
    }
}

void ZweipunktWebView::did_prepare_hint_activation(WebContentPage& page, u64 request_id, JsonValue const& result)
{
    // NB: Only the process that was asked answers, and only once.
    auto activation_entry = m_hint_activations.get(request_id);
    if (!activation_entry.has_value() || activation_entry->page.ptr() != &page)
        return;
    auto activation = m_hint_activations.take(request_id).release_value();
    auto session_id = JsonValue { activation.session_id };

    auto const* answer = result.is_object() ? &result.as_object() : nullptr;
    auto action = answer ? answer->get_string("action"sv).value_or({}) : String {};
    if (action == "focus"sv)
        return;
    if (action == "tampered"sv) {
        send_hint_error("the labels were tampered with, so nothing was activated"sv, session_id);
        return;
    }
    if (action != "click"sv) {
        send_hint_error("the element to activate is gone or covered"sv, session_id);
        return;
    }

    auto prepared = prepared_click(page, *answer, activation.node);
    if (!prepared.has_value()) {
        send_hint_error("the element to activate cannot be clicked"sv, session_id);
        return;
    }

    HintClick click { session_id.as_integer<u64>(), {}, page, MonotonicTime::now() + hint_answer_timeout };
    auto now = MonotonicTime::now();
    m_hint_clicks.remove_all_matching([&](auto const&, auto const& click) { return click.deadline < now; });
    click_guarded(prepared->position, [&](Vector<u64> event_ids) {
        for (auto& guard : prepared->guards) {
            guard.page->async_hints_guard_click(request_id, guard.element, guard.frame, guard.root, event_ids);
            click.pages.append(guard.page);
        }
    });
    m_hint_clicks.set(request_id, move(click));
}

Optional<ZweipunktWebView::PreparedClick> ZweipunktWebView::prepared_click(WebContentPage& page, JsonObject const& answer, Web::UniqueNodeID element) const
{
    auto x = number(answer, "x"sv);
    auto y = number(answer, "y"sv);
    if (!x.has_value() || !y.has_value() || !(*x >= 0 && *x < maximum_viewport_dimension) || !(*y >= 0 && *y < maximum_viewport_dimension))
        return {};

    // The local root the point is in must be one the process hosts.
    CanonicalNavigable const* root = &traversable();
    if (auto name = answer.get_string("navigable"sv); name.has_value()) {
        auto id = ZweipunktProtocol::hint_navigable_from_name(*name);
        auto navigable = id.has_value() ? traversable().find(*id) : OptionalNone {};
        if (!navigable.has_value() || !navigable->has_remote_host())
            return {};
        root = &*navigable;
    }
    if (traversable().page_hosting(*root).ptr() != &page)
        return {};

    // The click goes into the view at the point in its viewport, as a click of the user's mouse does, so each process
    // the events pass through hit-tests them on their way: those hosting a document around the element must find the frame
    // the element is in, the one hosting the element must find the element.
    auto offset = traversable().local_root_offset(*root);
    PreparedClick click { { static_cast<int>(*x) + offset.x().value(), static_cast<int>(*y) + offset.y().value() }, {} };
    if (!Gfx::IntRect { {}, viewport_size().to_type<int>() }.contains(click.position))
        return {};

    // The local root that holds a navigable in the process hosting it: none for the top-level traversable.
    auto local_root_id_of = [](CanonicalNavigable const& navigable) -> Optional<Web::HTML::CrossProcessId> {
        for (auto const* ancestor = &navigable; ancestor->parent(); ancestor = ancestor->parent()) {
            if (ancestor->has_remote_host())
                return ancestor->id();
        }
        return {};
    };
    click.guards.append({ page, element, {}, local_root_id_of(*root) });
    for (auto const* navigable = root; navigable; navigable = navigable->parent()) {
        if (!navigable->has_remote_host())
            continue;
        auto parent_page = traversable().page_hosting(*navigable->parent());
        if (!parent_page || !parent_page->is_open())
            return {};
        click.guards.append({ *parent_page, {}, navigable->id(), local_root_id_of(*navigable->parent()) });
    }
    return click;
}

void ZweipunktWebView::click_guarded(Gfx::IntPoint position, Function<void(Vector<u64> event_ids)> const& guard)
{
    auto first_id = next_input_event_id();
    guard({ first_id, first_id + 1, first_id + 2 });

    // NB: The events take the connection the guards took, after them.
    enqueue_input_event_bypassing_compositor(mouse_event(Web::MouseEvent::Type::MouseMove, position, MouseButton::None, MouseButton::None, KeyModifier::Mod_None));
    auto down = mouse_event(Web::MouseEvent::Type::MouseDown, position, MouseButton::Primary, MouseButton::Primary, KeyModifier::Mod_None);
    down.click_count = 1;
    enqueue_input_event_bypassing_compositor(move(down));
    auto up = mouse_event(Web::MouseEvent::Type::MouseUp, position, MouseButton::Primary, MouseButton::None, KeyModifier::Mod_None);
    up.click_count = 1;
    enqueue_input_event_bypassing_compositor(move(up));
    VERIFY(next_input_event_id() == first_id + 3);
}

static constexpr auto element_retry_interval = AK::Duration::from_milliseconds(100);
static constexpr auto input_retry_interval = AK::Duration::from_milliseconds(5);

void ZweipunktWebView::did_finish_hint_activation(WebContentPage& page, u64 request_id, bool clicked)
{
    // NB: The processes guarding the click of an element say how it ended, as they do for a hint: the one that has the
    //     element that it was clicked, and any of them that the click missed. A process that let the press through
    //     cancels it.
    auto guards_the_click = [&](auto const& guards) {
        return any_of(guards, [&](auto const& guarding) { return guarding.ptr() == &page; });
    };
    auto cancel = [&](auto const& guards) {
        for (auto& guarding : guards) {
            if (guarding->is_open())
                guarding->async_hints_cancel_click(request_id);
        }
    };
    Optional<u64> element_id;
    for (auto const& [id, element] : m_element_requests) {
        if (element.click == request_id && guards_the_click(element.guards))
            element_id = id;
    }
    if (element_id.has_value()) {
        auto& element = m_element_requests.find(*element_id)->value;
        if (!clicked) {
            cancel(element.guards);
            if (element.type != "click"sv) {
                finish_element_request(*element_id, "the dialog was closed, but the click that it held up did not reach its element"_string);
                return;
            }
            // Nothing was clicked: the press was dropped, or cancelled when the release missed. The element is looked
            // for again, as one that is covered: a page that puts in what it fetched moves what is below.
            element.click = 0;
            element.guards.clear();
            element.obstacle = "moved"_string;
            element.retry->start(element_retry_interval);
            return;
        }
        if (element.asked.ptr() != &page)
            return;
        // The page has had the click. A load that began meanwhile is waited for.
        // NB: A request that a script of the page made with the click can be told a task later.
        element.click = 0;
        element.awaits_load = true;
        element.settles_again = true;
        ask_about_element(*element_id);
        return;
    }
    if (m_held_up_wait.has_value() && m_held_up_wait->click == request_id && guards_the_click(m_held_up_wait->guards)) {
        if (clicked && m_held_up_wait->page.ptr() != &page)
            return;
        // NB: The click was answered when the dialog held it up. A dialog_closed that waits later hears how it ended.
        m_held_up_wait->click_reported = true;
        m_held_up_wait->click_missed = !clicked;
        if (!clicked)
            cancel(m_held_up_wait->guards);
        return;
    }

    auto click = m_hint_clicks.get(request_id);
    if (!click.has_value() || !any_of(click->pages, [&](auto const& guarding) { return guarding.ptr() == &page; }))
        return;
    if (clicked && click->element_page.ptr() != &page)
        return;
    auto finished = m_hint_clicks.take(request_id).release_value();
    if (clicked)
        return;

    // NB: A process that let the press through cancels it.
    for (auto& guarding : finished.pages) {
        if (guarding->is_open())
            guarding->async_hints_cancel_click(request_id);
    }
    send_hint_error("the element moved or was covered before the click, so nothing was activated"sv, JsonValue { finished.session_id });
}

// What a message did to the page before it waited, for the error that tells what did not follow.
static StringView what_was_done(auto const& element)
{
    auto const& type = element.type;
    if (type == "click"sv)
        return "the click was made"sv;
    if (type == "press"sv)
        return "the key was pressed"sv;
    if (type == "fill"sv)
        return element.keys.is_empty() ? "the field was filled"sv : "the text was typed"sv;
    if (type == "history"sv)
        return "the step through the history was made"sv;
    if (type == "dialog_closed"sv)
        return "the dialog was closed"sv;
    return "the page has the answer"sv;
}

void ZweipunktWebView::handle_element_request(StringView type, JsonObject const& object)
{
    auto request = echoed(object, "request"sv);
    if (request.is_null()) {
        send_error(wire_formatted("{} needs a request", type));
        return;
    }
    auto element = ZweipunktProtocol::element_request_from(type, object);
    if (element.is_error()) {
        send_error(element.error().string_literal(), move(request));
        return;
    }
    if (!page().is_open()) {
        send_error("the page crashed"sv, move(request));
        return;
    }

    auto path = type == "screenshot"sv ? object.get_string("path"sv).map([](auto const& path) { return path.to_byte_string(); }) : Optional<ByteString> {};
    ask_about_element(add_element_request(move(request), type, element.release_value(), move(path)));
}

u64 ZweipunktWebView::add_element_request(JsonValue request, StringView type, ZweipunktProtocol::ElementRequest element, Optional<ByteString> path)
{
    auto id = m_server.next_request_id();
    auto timeout = Core::Timer::create_single_shot(element.timeout, [weak_this = make_weak_ptr<ZweipunktWebView>(), id] {
        if (weak_this)
            weak_this->element_request_timed_out(id);
    });
    auto retry = Core::Timer::create_single_shot(element_retry_interval, [weak_this = make_weak_ptr<ZweipunktWebView>(), id] {
        if (weak_this)
            weak_this->retry_element_request(id);
    });
    m_element_requests.set(id,
        ElementRequest {
            .request = move(request),
            .type = MUST(String::from_utf8(type)),
            .selector = move(element.selector),
            .ref = element.ref,
            .text = move(element.text),
            .key = element.key,
            .modifiers = element.modifiers,
            .keys = move(element.keys),
            .offset = element.offset,
            .limit = element.limit,
            .path = move(path),
            .time = element.timeout,
            .timeout = timeout,
            .retry = retry,
        });
    timeout->start();
    return id;
}

// Whether the view loads a document or is about to. A navigation is a load from its start, also while the page is asked
// whether it may be left, which is before the view is told that it loads, and so are a reload and a step through the
// history while their steps wait or run. With loads_before, the load of a document that was one of that many is none;
// a navigation that has yet to commit and the steps count all the same.
bool ZweipunktWebView::load_is_under_way(Optional<u64> loads_before) const
{
    if (has_traversable() && (traversable().has_uncommitted_navigation() || traversable().has_history_steps()))
        return true;
    return is_loading() && loads_before != m_loads_begun;
}

// How long the answer to a click or other input waits for what the page does once it has handled it, and how long
// the page has for what it does with the last answer of the network, as to show it at the next frame.
static constexpr auto request_wait_limit = AK::Duration::from_seconds(3);
static constexpr auto request_settle_time = AK::Duration::from_milliseconds(100);

// Whether a document that has handled the input is at what that made it ask of the network, as a script that fetches
// the next page and shows it without a load.
bool ZweipunktWebView::awaits_requests(ElementRequest& element)
{
    if (m_network_request_count == *element.requests_before)
        return false;
    auto is_under_way = any_of(m_network_requests_under_way, [&](auto const& request) { return request.value > *element.requests_before; });
    if (!is_under_way && MonotonicTime::now() - m_network_request_ended >= request_settle_time)
        return false;
    if (MonotonicTime::now() - *element.input_over_at < request_wait_limit) {
        element.settles_again = true;
        return true;
    }
    // NB: A request that the page gives up has no end, and one can go on for as long as the page is shown.
    element.requests_before = {};
    element.settles_again = false;
    element.is_unsettled = true;
    return false;
}

// Whether what the page does now can come of the message: its click or other input was sent, or it answered a dialog.
static bool has_acted_on_the_page(auto const& element)
{
    return element.click != 0 || element.awaits_load || element.type == "dialog_closed"sv;
}

// Whether the page was told to fill a field and has yet to say that it has, or what is in the way.
static bool is_being_filled(auto const& element)
{
    return element.type == "fill"sv && !element.awaits_load && element.loads_before.has_value();
}

// The name of a download that the answer waits for, which one to a control connection does.
Optional<String> ZweipunktWebView::download_under_way(ElementRequest const& element) const
{
    if (!ZweipunktServer::control_connection_of(element.request).has_value())
        return {};
    return m_server.download_under_way(element.downloads.span());
}

Optional<u64> ZweipunktWebView::dialog_that_holds_the_page_up() const
{
    if (MonotonicTime::now() - m_dialog_opened_at < dialog_answer_grace)
        return {};
    for (auto const& request : m_open_requests) {
        if (request.kind == RequestKind::Dialog)
            return request.id;
    }
    return {};
}

// A control connection is told of the dialog, which it can answer, where the client's request waits for the user. The
// page runs no script and paints nothing for a screenshot until then.
void ZweipunktWebView::fail_requests_that_a_dialog_holds_up()
{
    if (!dialog_that_holds_the_page_up().has_value())
        return;
    Vector<u64> held_up;
    for (auto const& [id, pending] : m_pending_requests) {
        if (pending.kind == PendingRequestKind::Eval && ZweipunktServer::control_connection_of(pending.request).has_value())
            held_up.append(id);
    }
    for (auto id : held_up) {
        if (auto pending = m_pending_requests.take(id); pending.has_value())
            send_error(dialog_in_the_way, move(pending->request));
    }
    if (m_pending_screenshot.has_value() && ZweipunktServer::control_connection_of(m_pending_screenshot->request).has_value()) {
        if (auto screenshot = take_pending_screenshot(); screenshot.has_value())
            send_error(dialog_in_the_way, move(screenshot->request));
    }
    // A page that opened the dialog while it acted on an element, as from a handler of the focus or of the pointer,
    // does not answer until the dialog is closed.
    Vector<u64> asked;
    for (auto const& [id, element] : m_element_requests) {
        if (element.question != 0 && !element.outline.has_value() && !has_acted_on_the_page(element) && ZweipunktServer::control_connection_of(element.request).has_value())
            asked.append(id);
    }
    for (auto id : asked) {
        // The page goes on with a fill whose handler opened the dialog once that is closed, and the dialog_closed waits
        // for what it begins.
        auto const& element = m_element_requests.find(id)->value;
        if (auto dialog = *dialog_that_holds_the_page_up(); is_being_filled(element) && (!m_held_up_wait.has_value() || m_held_up_wait->dialog != dialog)) {
            m_held_up_wait = HeldUpWait { dialog, 0, {}, {}, element.loads_before, element.requests_before };
            m_held_up_wait->input_page = element.asked;
        }
        finish_element_request(id, MUST(String::from_utf8(dialog_in_the_way)));
    }
}

void ZweipunktWebView::ask_about_element(u64 id)
{
    auto found = m_element_requests.find(id);
    if (found == m_element_requests.end() || !page().is_open())
        return;
    auto& element = found->value;
    auto is_wait_for_load = element.type == "wait_for_load"sv;
    if (is_wait_for_load || element.type == "dialog_closed"sv || element.click != 0 || element.awaits_load) {
        // What is waited for: the page that guards a click to say how it ended, or the page to handle the keys of a
        // press and to run the tasks that they queued, then a load and the downloads that began since they were sent.
        // A wait_for_load waits for any load, and for the downloads that began since it came.
        auto has_sent_input = element.awaits_tasks || (element.input != 0 && !has_pending_input_event(element.input));
        // NB: The keys of a press went to the page that has the focus, which queued what they led to.
        auto& settling = element.input_page && element.input_page->is_open() && hosts_a_document(*element.input_page) ? *element.input_page : page();
        if (has_sent_input && (element.question == 0 || element.asked.ptr() != &settling)) {
            element.question = m_server.next_request_id();
            element.asked = settling;
            settling.async_act_on_element(element.question, "settled"_string, {}, {}, {}, {}, {}, 0);
        }
        auto waits_for_input = element.click != 0 || element.input != 0 || element.awaits_tasks;
        auto waits_for_load = is_wait_for_load ? load_is_under_way() : element.awaits_load && load_is_under_way(element.loads_before);
        auto waits_for_download = download_under_way(element).has_value();
        // A document that stays is waited for until it has what it asked the network for, and then runs its tasks
        // once more, with which it can ask for more or begin a load.
        auto page_stays = !waits_for_input && !waits_for_load && element.requests_before.has_value();
        if (page_stays && !element.input_over_at.has_value())
            element.input_over_at = MonotonicTime::now();
        auto waits_for_requests = page_stays && awaits_requests(element);
        if (page_stays && !waits_for_requests && exchange(element.settles_again, false)) {
            element.awaits_tasks = true;
            ask_about_element(id);
            return;
        }
        if (!waits_for_input && !waits_for_load && !waits_for_download && !waits_for_requests) {
            // The answer says how the page that the view shows was loaded.
            if (auto error = load_error(); error.has_value() && (is_wait_for_load || element.waited_for_load)) {
                if (is_wait_for_load)
                    finish_element_request(id, wire_formatted("the page could not be loaded: {}", *error));
                else
                    finish_element_request(id, wire_formatted("{}, but the page could not be loaded: {}", what_was_done(element), *error));
                return;
            }
            finish_element_request(id, {}, is_wait_for_load ? response_status() : Optional<u16> {});
            return;
        }
        // NB: A dialog holds no download up.
        if (auto dialog = dialog_that_holds_the_page_up(); dialog.has_value() && (waits_for_input || waits_for_load || waits_for_requests)) {
            if (is_wait_for_load) {
                auto is_for_control_connection = ZweipunktServer::control_connection_of(element.request).has_value();
                finish_element_request(id, is_for_control_connection ? MUST(String::from_utf8(dialog_in_the_way)) : "a dialog holds the page up"_string);
                return;
            }
            // NB: Of two clicks that the dialog holds up, the later one is kept, unless the first has missed.
            if (!m_held_up_wait.has_value() || m_held_up_wait->dialog != *dialog || (!m_held_up_wait->click_missed && element.click >= m_held_up_wait->click)) {
                m_held_up_wait = HeldUpWait { *dialog, element.click, element.asked, element.guards, element.loads_before, element.requests_before };
                m_held_up_wait->input = element.input;
                m_held_up_wait->input_page = element.input_page;
            }
            finish_element_request(id, {});
            return;
        }
        if (waits_for_load) {
            element.obstacle = "loading"_string;
            element.waited_for_load = true;
        }
        // NB: The page handles a key within milliseconds, and the view looks again for that.
        element.retry->start(element.input != 0 && has_pending_input_event(element.input) ? input_retry_interval : element_retry_interval);
        return;
    }
    element.pages_to_ask.clear();
    element.pages_to_place_frames.clear();
    element.places_frames = false;
    element.finds = false;
    element.hidden_frames.clear();
    element.outline.clear();
    element.obstacle_of_round = {};
    element.frames_to_show.clear();
    element.page_with_element = nullptr;
    element.has_shown_frames = false;
    // An element can be in any document of the view. A press without an element asks the page of the top-level
    // document whether it takes the key, and an outline of the page begins with that document.
    if (element.selector.has_value() || element.ref.has_value())
        element.pages_to_ask = pages_with_documents();
    else
        element.pages_to_ask.append(page());
    // NB: A page tells of its frames after the pages of the frames around its outermost one have.
    if (element.pages_to_ask.size() > 1)
        element.pages_to_place_frames = element.pages_to_ask;
    ask_next_page_about_element(id);
}

Vector<NonnullRefPtr<WebContentPage>> ZweipunktWebView::pages_with_documents() const
{
    Vector<NonnullRefPtr<WebContentPage>> pages;
    pages.append(page());
    traversable().for_each_in_inclusive_subtree([&](CanonicalNavigable const& navigable) {
        auto host = traversable().page_hosting(navigable);
        if (host && host->is_open() && !any_of(pages, [&](auto const& known) { return known.ptr() == host.ptr(); }))
            pages.append(host.release_nonnull());
        return IterationDecision::Continue;
    });
    return pages;
}

void ZweipunktWebView::retry_element_request(u64 id)
{
    auto found = m_element_requests.find(id);
    if (found == m_element_requests.end())
        return;
    auto& element = found->value;
    if (element.question != 0 && element.has_grace) {
        NonnullRefPtr<WebContentPage> asked = *element.asked;
        did_act_on_element(asked, element.question, {}, false);
        return;
    }
    ask_about_element(id);
}

// A page that hosts only documents of frames has this long to answer: after that it is taken to have nothing to say, so
// that it does not hold up what the other pages have.
static constexpr auto frame_page_grace = AK::Duration::from_milliseconds(500);

// NB: The refs that a page gives beyond these for one answer are not kept from the pages that are asked later. A click
//     and a hover give one at most, to what covers the element.
static constexpr u64 refs_for_an_outline = 1'000'000;
static constexpr u64 refs_for_a_cover = 1;

void ZweipunktWebView::ask_next_page_about_element(u64 id)
{
    auto& element = m_element_requests.find(id)->value;
    element.question = m_server.next_request_id();
    element.retry->stop();
    element.finds = false;
    element.pages_to_place_frames.remove_all_matching([](auto const& page) { return !page->is_open(); });
    element.places_frames = !element.pages_to_place_frames.is_empty();
    auto asked = element.places_frames ? element.pages_to_place_frames.take_first() : element.pages_to_ask.take_first();
    element.asked = asked;
    element.has_grace = asked.ptr() != &page();
    if (element.has_grace)
        element.retry->start(frame_page_grace);
    if (element.places_frames) {
        asked->async_act_on_element(element.question, "place_frames"_string, {}, {}, {}, {}, {}, 0);
        return;
    }
    if (element.type == "request_snapshot"sv) {
        auto selector = element.selector.map([](auto const& selector) { return Utf16String::from_utf8(selector); });
        asked->async_outline_page(element.question, move(selector), element.ref, {}, hidden_frames_of(element, asked), keep_refs_for_answer(element, refs_for_an_outline));
        return;
    }
    // A page of frames is first asked whether it has the element, and only the one that has it is told what to do with
    // it: no other hears the text of a fill, and one that answers too late has done nothing to its documents.
    element.finds = element.has_grace && element.type != "wait_for"sv;
    act_on_element_of(element, asked);
}

void ZweipunktWebView::act_on_element_of(ElementRequest& element, WebContentPage& asked)
{
    auto selector = element.selector.map([](auto const& selector) { return Utf16String::from_utf8(selector); });
    auto action = element.type;
    if (element.finds)
        action = "wait_for"_string;
    else if (element.type == "press"sv && !selector.has_value() && !element.ref.has_value())
        action = "ready"_string;
    else if (element.type == "fill"sv && !element.keys.is_empty())
        action = "type"_string;
    // NB: What the page begins with the text can be told before its answer.
    if (element.type == "fill"sv) {
        element.loads_before = element.finds ? Optional<u64> {} : m_loads_begun;
        element.requests_before = m_network_request_count;
        element.opened.clear();
        element.downloads.clear();
        element.popup_blocked = {};
    }
    auto text = element.finds ? Utf16String {} : Utf16String::from_utf8(element.text);
    auto first_new_ref = action.is_one_of("click"sv, "hover"sv) ? keep_refs_for_answer(element, refs_for_a_cover) : 0;
    asked.async_act_on_element(element.question, move(action), selector.value_or({}), element.ref, move(text), {}, hidden_frames_of(element, asked), first_new_ref);
}

Vector<Web::HTML::CrossProcessId> ZweipunktWebView::hidden_frames_of(ElementRequest const& element, WebContentPage const& page) const
{
    Vector<Web::HTML::CrossProcessId> hidden;
    if (element.hidden_frames.is_empty())
        return hidden;
    traversable().for_each_in_subtree([&](CanonicalNavigable const& navigable) {
        if (!navigable.has_remote_host() || traversable().page_hosting(navigable).ptr() != &page)
            return IterationDecision::Continue;
        for (auto const* around = &navigable; around; around = around->parent()) {
            if (element.hidden_frames.contains(around->id())) {
                hidden.append(navigable.id());
                break;
            }
        }
        return IterationDecision::Continue;
    });
    return hidden;
}

bool ZweipunktWebView::hosts_a_document(WebContentPage const& page) const
{
    return any_of(pages_with_documents(), [&](auto const& hosting) { return hosting.ptr() == &page; });
}

void ZweipunktWebView::show_next_frame(u64 id)
{
    auto& element = m_element_requests.find(id)->value;
    while (!element.frames_to_show.is_empty()) {
        auto shown = element.frames_to_show.take_first();
        if (!shown.around->is_open())
            continue;
        element.question = m_server.next_request_id();
        element.asked = shown.around;
        shown.around->async_act_on_element(element.question, "show_frame"_string, {}, {}, {}, shown.frame, {}, 0);
        element.has_grace = true;
        element.retry->start(frame_page_grace);
        return;
    }
    // The page that has the element knows where its frame is, and is asked again.
    auto with_element = element.page_with_element.release_nonnull();
    if (!with_element->is_open()) {
        ask_about_element(id);
        return;
    }
    element.pages_to_ask.prepend(move(with_element));
    ask_next_page_about_element(id);
}

u64 ZweipunktWebView::keep_refs_for_answer(ElementRequest& element, u64 count)
{
    element.kept_refs = ElementRequest::RunOfRefs { m_next_ref, count };
    m_next_ref += count;
    return element.kept_refs->first;
}

void ZweipunktWebView::did_give_refs(ElementRequest::RunOfRefs kept, u64 next_ref)
{
    if (m_next_ref == kept.first + kept.count)
        m_next_ref = kept.first;
    m_next_ref = max(m_next_ref, min(next_ref, kept.first + kept.count));
}

void ZweipunktWebView::ask_for_next_frame_of_outline(u64 id)
{
    auto& element = m_element_requests.find(id)->value;
    auto& outline = *element.outline;
    for (; outline.part < outline.parts.size(); ++outline.part, outline.frame = 0) {
        for (; outline.frame < outline.parts[outline.part].frames.size(); ++outline.frame) {
            auto frame = outline.parts[outline.part].frames[outline.frame].navigable;
            // A page tells of the frames in its documents, each once.
            auto navigable = traversable().find(frame);
            if (!navigable.has_value() || !navigable->has_remote_host() || !navigable->parent())
                continue;
            if (traversable().page_hosting(*navigable->parent()).ptr() != outline.hosts[outline.part].ptr())
                continue;
            auto host = traversable().page_hosting(*navigable);
            if (!host || !host->is_open() || outline.asked_for.set(frame) != HashSetResult::InsertedNewEntry)
                continue;
            element.question = m_server.next_request_id();
            element.asked = host;
            host->async_outline_page(element.question, {}, {}, frame, {}, keep_refs_for_answer(element, refs_for_an_outline));
            element.has_grace = true;
            element.retry->start(frame_page_grace);
            return;
        }
    }
    finish_outline(id);
}

void ZweipunktWebView::finish_outline(u64 id)
{
    auto const& element = m_element_requests.find(id)->value;
    auto outline = ZweipunktProtocol::assemble_outline(element.outline->parts);
    auto piece = ZweipunktProtocol::piece_of_outline(outline, element.offset, element.limit);
    auto snapshot = message("snapshot"sv);
    snapshot.set("text"sv, MUST(String::from_utf8(piece.text)));
    snapshot.set("total"sv, static_cast<u64>(outline.bytes().size()));
    if (element.outline->covered_by.has_value())
        snapshot.set("covered_by"sv, wire_text(element.outline->covered_by->bytes_as_string_view()));
    if (piece.next.has_value())
        snapshot.set("next"sv, *piece.next);
    finish_element_request(id, {}, {}, move(snapshot));
}

String ZweipunktWebView::element_error(ElementRequest const& element, StringView obstacle)
{
    auto selector = element.selector.value_or({});
    // The element, as the message names it.
    auto found = element.ref.has_value() ? wire_formatted("e{}", *element.ref) : wire_formatted("what {} finds", selector);

    if (obstacle == "loading"sv)
        return "the page still loads"_string;
    if (obstacle == "stale"sv)
        return wire_formatted("{} names no element of the page as it is now: take a new snapshot for the refs of the page", found);
    if (obstacle == "missing"sv)
        return element.selector.has_value() ? wire_formatted("nothing matches {}", selector) : "the view has no page"_string;
    if (obstacle == "hidden"sv)
        return element.ref.has_value() ? wire_formatted("{} does not show", found) : wire_formatted("nothing that matches {} shows", selector);
    if (obstacle == "silent"sv)
        return wire_formatted("a frame of the page gave no answer, and the rest of the page does not have {}", element.ref.has_value() ? found : wire_formatted("what {} matches", selector));
    if (obstacle == "disabled"sv)
        return wire_formatted("{} is disabled", found);
    if (obstacle == "read_only"sv)
        return wire_formatted("{} is read-only", found);
    if (obstacle == "covered"sv)
        return element.covered_by.has_value() ? wire_formatted("{} is covered by {}", found, *element.covered_by) : wire_formatted("{} is covered", found);
    if (obstacle == "moved"sv)
        return wire_formatted("{} moved or was covered before each click, so nothing was clicked", found);
    if (obstacle == "unfocused"sv)
        return wire_formatted("{} does not keep the focus", found);
    if (obstacle == "dialog"sv)
        return "a dialog holds the page up"_string;
    if (obstacle == "paused"sv)
        return "a script of the page waits"_string;
    if (obstacle == "bad_selector"sv)
        return wire_formatted("{} is not a selector", selector);
    if (obstacle == "not_fillable"sv)
        return wire_formatted("{} is neither a text field nor a select", found);
    if (obstacle == "no_option"sv)
        return element.ref.has_value() ? wire_formatted("{} has no option {} to choose", found, element.text) : wire_formatted("the select that {} finds has no option {} to choose", selector, element.text);
    if (obstacle == "not_taken"sv)
        return wire_formatted("{} does not take the value {}", found, element.text);
    return "the page gave an answer that cannot be used"_string;
}

void ZweipunktWebView::did_act_on_element(WebContentPage& page, u64 question, JsonValue const& result, bool in_time)
{
    // NB: Only the page that was asked answers, and an answer can come after the time is over.
    Optional<u64> id;
    for (auto const& [key, element] : m_element_requests) {
        if (element.question == question && element.asked.ptr() == &page)
            id = key;
    }
    if (!id.has_value())
        return;
    auto& element = m_element_requests.find(*id)->value;
    element.question = 0;
    element.has_grace = false;
    element.retry->stop();
    auto const* answer = result.is_object() ? &result.as_object() : nullptr;
    auto status = answer ? answer->get_string("status"sv).value_or({}) : String {};
    // A page told of the frames in its documents: those of the view that are in a document that the page hosts.
    if (element.places_frames) {
        // NB: Whether the frames of a page that gave no answer show is not known, so what is in them is left alone.
        if (!in_time) {
            traversable().for_each_in_inclusive_subtree([&](CanonicalNavigable const& frame) {
                if (frame.parent() && traversable().page_hosting(*frame.parent()).ptr() == &page && traversable().page_hosting(frame).ptr() != &page)
                    element.hidden_frames.set(frame.id());
                return IterationDecision::Continue;
            });
        }
        if (auto hidden = answer ? answer->get_array("hidden"sv) : Optional<JsonArray const&> {}; hidden.has_value()) {
            hidden->for_each([&](JsonValue const& name) {
                auto id_of_frame = name.is_string() ? ZweipunktProtocol::hint_navigable_from_name(name.as_string()) : Optional<Web::HTML::CrossProcessId> {};
                auto frame = id_of_frame.has_value() ? traversable().find(*id_of_frame) : OptionalNone {};
                if (frame.has_value() && frame->parent() && traversable().page_hosting(*frame->parent()).ptr() == &page)
                    element.hidden_frames.set(*id_of_frame);
            });
        }
        ask_next_page_about_element(*id);
        return;
    }
    // NB: A page that gives no outline and tells of no cover has given no ref, unless it has yet to answer.
    if (auto kept = exchange(element.kept_refs, {}); kept.has_value() && in_time) {
        if (auto next_ref = status.is_one_of("outline"sv, "covered"sv) ? answer->get_u64("next_ref"sv) : Optional<u64> { kept->first }; next_ref.has_value())
            did_give_refs(*kept, *next_ref);
    }

    // The outline of a frame's document goes below the line of the frame. A page that has none to give leaves the
    // frame one line.
    if (element.outline.has_value()) {
        auto& outline = *element.outline;
        if (auto part = status == "outline"sv ? ZweipunktProtocol::parse_outline_answer(*answer) : Error::from_string_literal("no outline"); !part.is_error()) {
            outline.parts[outline.part].frames[outline.frame].part = outline.parts.size();
            outline.parts.append(move(part.value().part));
            outline.hosts.append(page);
        }
        ++outline.frame;
        ask_for_next_frame_of_outline(*id);
        return;
    }
    // A page around the frame of the element has scrolled it into view and told where it is.
    if (element.page_with_element) {
        show_next_frame(*id);
        return;
    }
    // What a page that no longer hosts a document of the view found is no element of the view.
    if (!hosts_a_document(page)) {
        ask_about_element(*id);
        return;
    }

    // The page of a frame has the element, and is told what to do with it.
    // NB: It has the rest of the time for that, as the page of the top-level document has: what one page has begun is
    // not left to the next.
    if (exchange(element.finds, false) && in_time && status == "done"sv) {
        element.obstacle = {};
        element.question = m_server.next_request_id();
        element.asked = page;
        act_on_element_of(element, page);
        return;
    }

    if (status == "settled"sv && (element.input != 0 || element.awaits_tasks)) {
        element.input = 0;
        element.awaits_tasks = false;
        ask_about_element(*id);
        return;
    }
    // A page that does not have the element leaves it to the next one, and so does one that did not answer in time.
    // When none has it, what was in the way is what the pages told: that a match does not show, before that a page
    // was silent, before that nothing matches.
    if (!in_time)
        status = "silent"_string;
    if (status.is_one_of("missing"sv, "hidden"sv, "stale"sv, "silent"sv)) {
        if (element.obstacle_of_round.is_empty() || status == "hidden"sv || (status == "silent"sv && element.obstacle_of_round != "hidden"sv))
            element.obstacle_of_round = status;
        element.pages_to_ask.remove_all_matching([](auto const& to_ask) { return !to_ask->is_open(); });
        if (!element.pages_to_ask.is_empty()) {
            ask_next_page_about_element(*id);
            return;
        }
        status = element.obstacle_of_round;
    }
    // A page whose element is in a frame that another process hosts gives no point of the element while the frame is
    // out of the view of a document around it. So the pages around the frame scroll it into view and tell where it is,
    // and the page is asked again.
    if (status.is_one_of("click"sv, "covered"sv) && !element.has_shown_frames) {
        auto root = answer->get_string("navigable"sv).map([](auto const& name) { return ZweipunktProtocol::hint_navigable_from_name(name); }).value_or({});
        auto navigable = root.has_value() ? traversable().find(*root) : OptionalNone {};
        if (navigable.has_value() && navigable->has_remote_host() && traversable().page_hosting(*navigable).ptr() == &page) {
            for (auto const* shown = &*navigable; shown->parent(); shown = shown->parent()) {
                auto around = shown->has_remote_host() ? traversable().page_hosting(*shown->parent()) : nullptr;
                if (around && around->is_open())
                    element.frames_to_show.prepend({ around.release_nonnull(), shown->id() });
            }
        }
        if (!element.frames_to_show.is_empty()) {
            element.has_shown_frames = true;
            element.page_with_element = page;
            show_next_frame(*id);
            return;
        }
    }
    if (status == "done"sv && element.type.is_one_of("wait_for"sv, "hover"sv)) {
        finish_element_request(*id, {});
        return;
    }
    // NB: The page has had the events of the fill, and a script can ask the network for something a task later.
    if (status == "done"sv && element.type == "fill"sv) {
        element.input_page = page;
        element.awaits_load = true;
        element.settles_again = true;
        ask_about_element(*id);
        return;
    }
    // A fill with keys has its text typed once the field has the focus and all of its text is selected.
    auto types_the_text = status == "selected"sv && element.type == "fill"sv;
    if (types_the_text || (status == "done"sv && element.type == "press"sv)) {
        element.loads_before = m_loads_begun;
        element.requests_before = m_network_request_count;
        auto press = [&](ZweipunktProtocol::Key const& key, Web::UIEvents::KeyModifier modifiers) {
            enqueue_input_event(key_event(Web::KeyEvent::Type::KeyDown, key.code, key.code_point, modifiers));
            enqueue_input_event(key_event(Web::KeyEvent::Type::KeyUp, key.code, key.code_point, modifiers));
        };
        if (types_the_text) {
            for (auto const& key : element.keys)
                press(key, Web::UIEvents::KeyModifier::Mod_None);
        } else {
            press(element.key, element.modifiers);
        }
        element.input = next_input_event_id() - 1;
        element.input_page = focused_navigable_host();
        element.awaits_load = true;
        ask_about_element(*id);
        return;
    }
    if (status.is_one_of("missing"sv, "hidden"sv, "silent"sv, "disabled"sv, "read_only"sv, "covered"sv, "dialog"sv, "paused"sv)) {
        if (status == "dialog"sv && ZweipunktServer::control_connection_of(element.request).has_value() && dialog_that_holds_the_page_up().has_value()) {
            finish_element_request(*id, MUST(String::from_utf8(dialog_in_the_way)));
            return;
        }
        element.obstacle = move(status);
        element.covered_by = answer ? answer->get_string("by"sv).copy() : Optional<String> {};
        element.retry->start(element_retry_interval);
        return;
    }
    if (status.is_one_of("bad_selector"sv, "stale"sv, "not_fillable"sv, "no_option"sv, "not_taken"sv, "unfocused"sv)) {
        finish_element_request(*id, element_error(element, status));
        return;
    }

    if (status == "outline"sv && element.type == "request_snapshot"sv) {
        if (auto part = ZweipunktProtocol::parse_outline_answer(*answer); !part.is_error()) {
            element.outline = ElementRequest::Outline { {}, {}, {}, 0, 0, answer->get_string("covered_by"sv).copy() };
            element.outline->parts.append(move(part.value().part));
            element.outline->hosts.append(page);
            ask_for_next_frame_of_outline(*id);
            return;
        }
    }

    auto node = answer ? number(*answer, "node"sv) : Optional<double> {};
    if (status == "node"sv && element.type == "screenshot"sv && node.has_value()) {
        if (m_pending_screenshot.has_value()) {
            finish_element_request(*id, "a screenshot is already being taken"_string);
            return;
        }
        auto screenshot = m_element_requests.take(*id).release_value();
        screenshot.timeout->stop();
        screenshot.retry->stop();
        set_pending_screenshot({ move(screenshot.request), move(screenshot.path), page, true });
        // NB: A page takes a screenshot of a node with a box in its top-level document alone, and has no such document in
        //     a process that hosts the document of a frame only.
        auto request = request_screenshot_of(page);
        if (answer->get_bool("by_boxes"sv).value_or(false))
            page.async_take_element_screenshot(request, Web::UniqueNodeID { static_cast<i64>(*node) });
        else
            page.async_take_dom_node_screenshot(request, Web::UniqueNodeID { static_cast<i64>(*node) });
        return;
    }

    if (status == "click"sv && element.type == "click"sv && node.has_value()) {
        if (auto click = prepared_click(page, *answer, Web::UniqueNodeID { static_cast<i64>(*node) }); click.has_value()) {
            element.click = m_server.next_request_id();
            element.loads_before = m_loads_begun;
            element.requests_before = m_network_request_count;
            element.guards.clear();
            click_guarded(click->position, [&](Vector<u64> event_ids) {
                for (auto& guard : click->guards) {
                    guard.page->async_hints_guard_click(element.click, guard.element, guard.frame, guard.root, event_ids);
                    element.guards.append(guard.page);
                }
            });
            // NB: A dialog can hold the click up.
            element.retry->start(element_retry_interval);
            return;
        }
    }
    finish_element_request(*id, "the page gave an answer that cannot be used"_string);
}

void ZweipunktWebView::element_request_timed_out(u64 id)
{
    auto found = m_element_requests.find(id);
    if (found == m_element_requests.end())
        return;
    auto& element = found->value;
    // NB: A frame whose page has yet to be asked for its outline stays one line.
    if (element.outline.has_value()) {
        finish_outline(id);
        return;
    }
    // NB: The page has handled the input, and no load came of it.
    if (element.input_over_at.has_value() && !load_is_under_way(element.loads_before) && !download_under_way(element).has_value()) {
        element.is_unsettled = true;
        finish_element_request(id, {});
        return;
    }
    auto milliseconds = element.time.to_milliseconds();
    String error;
    if (element.click != 0) {
        // NB: The click does not come after its answer.
        for (auto& guarding : element.guards) {
            if (guarding->is_open())
                guarding->async_hints_cancel_click(element.click);
        }
        error = element.type == "click"sv
            ? wire_formatted("the click was not over within {} ms", milliseconds)
            : wire_formatted("the dialog was closed, but the click that it held up was not over within {} ms", milliseconds);
    } else if (element.input != 0) {
        if (element.type.is_one_of("press"sv, "fill"sv))
            error = wire_formatted("{}, but the page was not done with it after {} ms", what_was_done(element), milliseconds);
        else
            error = wire_formatted("the dialog was closed, but the page was not done with the key that it held up after {} ms", milliseconds);
    } else if (element.awaits_tasks) {
        error = wire_formatted("the page was not done with the answer after {} ms", milliseconds);
    } else if (auto download = download_under_way(element); download.has_value()) {
        error = element.type == "wait_for_load"sv
            ? wire_formatted("the download of {} was not over after {} ms", *download, milliseconds)
            : wire_formatted("{}, but the download of {} was not over after {} ms", what_was_done(element), *download, milliseconds);
    } else if (element.awaits_load) {
        error = wire_formatted("{}, but the page still loads after {} ms", what_was_done(element), milliseconds);
    } else if (!element.obstacle.is_empty()) {
        error = wire_formatted("{}, after {} ms", element_error(element, element.obstacle), milliseconds);
    } else {
        error = wire_formatted("the page gave no answer within {} ms", milliseconds);
    }
    finish_element_request(id, move(error));
}

void ZweipunktWebView::finish_element_request(u64 id, Optional<String> error, Optional<u16> status, Optional<JsonObject> answer)
{
    auto element = m_element_requests.take(id);
    if (!element.has_value())
        return;
    element->timeout->stop();
    element->retry->stop();
    if (error.has_value()) {
        send_error(*error, move(element->request));
        return;
    }
    auto done = answer.has_value() ? answer.release_value() : message("done"sv);
    done.set("request"sv, move(element->request));
    if (status.has_value())
        done.set("status"sv, *status);
    if (element->is_unsettled)
        done.set("settled"sv, false);
    if (!element->opened.is_empty()) {
        JsonArray opened;
        for (auto view : element->opened)
            opened.must_append(view);
        done.set("opened"sv, move(opened));
    }
    if (element->popup_blocked.has_value())
        done.set("popup_blocked"sv, element->popup_blocked.release_value());
    send(done);
}

void ZweipunktWebView::did_open_view(u32 view)
{
    for (auto& [id, element] : m_element_requests) {
        if (has_acted_on_the_page(element) || is_being_filled(element))
            element.opened.append(view);
    }
}

void ZweipunktWebView::did_begin_download(u64 download)
{
    for (auto& [id, element] : m_element_requests) {
        if (has_acted_on_the_page(element) || is_being_filled(element) || element.type == "wait_for_load"sv)
            element.downloads.append(download);
    }
}

void ZweipunktWebView::did_refuse_window(String reason)
{
    for (auto& [id, element] : m_element_requests) {
        if (has_acted_on_the_page(element) || is_being_filled(element))
            element.popup_blocked = reason;
    }
}

void ZweipunktWebView::fail_element_requests(StringView text)
{
    auto requests = move(m_element_requests);
    for (auto& [id, element] : requests) {
        element.timeout->stop();
        element.retry->stop();
        send_error(text, move(element.request));
    }
}

static constexpr Array request_type_names = { "dialog"sv, "select"sv, "file_picker"sv, "color_picker"sv, "date_picker"sv, "permission"sv, "external_url"sv };

Optional<u64> ZweipunktWebView::open_request(RequestKind kind, JsonObject request)
{
    auto type = request_type_names[to_underlying(kind)];

    auto id = m_server.next_request_id();
    request.set("type"sv, type);
    request.set("view"sv, m_id);
    request.set("id"sv, id);

    // What the client cannot be asked, the page is not left waiting for.
    if (ZweipunktProtocol::encode_control_record(request).is_error()) {
        dbgln("zweipunkt: view {}: a {} request does not fit a record", m_id, type);
        send_error(wire_formatted("a {} request of the page does not fit a record", type));
        return {};
    }

    auto client_is_asked = m_client_knows_view && asks_client(kind);
    if (client_is_asked)
        send(request);
    m_open_requests.append({ id, kind, move(request), client_is_asked });
    if (kind == RequestKind::Dialog) {
        m_dialog_opened_at = MonotonicTime::now();
        if (!m_dialog_grace_timer) {
            // NB: The margin makes the dialog hold the page up when the timer fires.
            m_dialog_grace_timer = Core::Timer::create_single_shot(dialog_answer_grace + AK::Duration::from_milliseconds(20), [weak_this = make_weak_ptr<ZweipunktWebView>()] {
                if (weak_this)
                    weak_this->fail_requests_that_a_dialog_holds_up();
            });
        }
        m_dialog_grace_timer->restart();
    }
    return id;
}

bool ZweipunktWebView::open_dialog(Web::PendingDialog dialog, JsonObject request)
{
    withdraw_requests(RequestKind::Dialog);

    auto id = open_request(RequestKind::Dialog, move(request));
    if (!id.has_value()) {
        m_pending_dialog = dialog;
        close_pending_dialog(false, {});
        return false;
    }
    m_pending_dialog = dialog;
    m_dialog_request_id = id;
    return true;
}

void ZweipunktWebView::close_pending_dialog(bool accepted, Optional<Utf16String> prompt_response)
{
    m_dialog_request_id.clear();
    m_pending_prompt_text.clear();
    switch (exchange(m_pending_dialog, Web::PendingDialog::None)) {
    case Web::PendingDialog::None:
    case Web::PendingDialog::BeforeUnload:
        break;
    case Web::PendingDialog::Alert:
        alert_closed();
        break;
    case Web::PendingDialog::Confirm:
        confirm_closed(accepted);
        break;
    case Web::PendingDialog::Prompt:
        prompt_closed(accepted ? move(prompt_response) : Optional<Utf16String> {});
        break;
    }
}

// A dialog is for whoever can answer it. What else the page of a view with an owner asks came of what a program did
// there, so the client is asked only while it shows the view.
bool ZweipunktWebView::asks_client(RequestKind kind) const
{
    return kind == RequestKind::Dialog || !m_owner.has_value() || is_visible_to_client();
}

// Sends the client what the page asks and the client has yet to be asked: all of it when the client connects, and
// what was left out for a view that it did not show when it shows the view.
void ZweipunktWebView::ask_client_what_is_open()
{
    if (!m_client_knows_view)
        return;
    for (auto& request : m_open_requests) {
        if (request.client_is_asked || !asks_client(request.kind))
            continue;
        request.client_is_asked = true;
        send(request.message);
        if (auto permission = m_permission_requests.get(request.id); permission.has_value())
            did_show_permission_prompt(*permission);
    }
}

// Takes what the page asked for the answer to it. A control connection is told of an answer that names no request
// or no time to wait, which leaves the request open, and after its answer the client stops asking its user.
Optional<ZweipunktWebView::OpenRequest> ZweipunktWebView::take_request(RequestKind kind, JsonObject const& answer)
{
    auto answer_to = echoed(answer, "request"sv);
    auto is_from_control_connection = ZweipunktServer::control_connection_of(answer_to).has_value();
    if (is_from_control_connection) {
        if (auto wait = ZweipunktProtocol::element_request_from("dialog_closed"sv, answer); wait.is_error()) {
            send_error(wait.error().string_literal(), move(answer_to));
            return {};
        }
    }
    auto id = answer.get_u64("id"sv);
    auto index = m_open_requests.find_first_index_if([&](auto const& request) { return request.kind == kind && request.id == id; });
    if (!index.has_value()) {
        // NB: The client can answer a request that is gone meanwhile.
        if (is_from_control_connection)
            send_error(wire_formatted("the page has no {} with this id", request_type_names[to_underlying(kind)]), move(answer_to));
        return {};
    }
    auto request = m_open_requests.take(*index);
    if (is_from_control_connection) {
        auto cancelled = message("request_cancelled"sv);
        cancelled.set("id"sv, request.id);
        send(cancelled);
    }
    return request;
}

// Answers the control connection whose message answered what the page asked, once the page has taken the answer and
// has loaded what that led to.
void ZweipunktWebView::confirm_answer(StringView type, JsonObject const& object)
{
    auto answer_to = echoed(object, "request"sv);
    if (!ZweipunktServer::control_connection_of(answer_to).has_value())
        return;
    // NB: take_request() has looked at the time to wait.
    auto id = add_element_request(move(answer_to), type, MUST(ZweipunktProtocol::element_request_from("dialog_closed"sv, object)), {});
    // A page that has crashed runs nothing, and what it asked for the view is answered all the same.
    if (!page().is_open()) {
        finish_element_request(id, {});
        return;
    }
    auto& element = m_element_requests.find(id)->value;
    element.loads_before = m_loads_begun;
    element.requests_before = m_network_request_count;
    element.awaits_tasks = true;
    element.awaits_load = true;
    ask_about_element(id);
}

// The request is over without an answer: the client is told to stop asking, and whoever waited for the answer is
// forgotten.
void ZweipunktWebView::withdraw_request(OpenRequest const& request)
{
    if (m_dialog_request_id == request.id) {
        m_dialog_request_id.clear();
        m_pending_dialog = Web::PendingDialog::None;
        m_pending_prompt_text.clear();
    }
    if (m_before_unload.has_value() && m_before_unload->request_id == request.id)
        m_before_unload.clear();
    m_permission_callbacks.remove(request.id);
    m_permission_requests.remove(request.id);
    m_external_url_callbacks.remove(request.id);

    auto cancelled = message("request_cancelled"sv);
    cancelled.set("id"sv, request.id);
    send(cancelled);
}

// The page asks one thing of a kind at a time, so a request the client never answered is over once another comes.
void ZweipunktWebView::withdraw_requests(RequestKind kind)
{
    for (size_t index = 0; index < m_open_requests.size();) {
        if (m_open_requests[index].kind == kind)
            withdraw_request(m_open_requests.take(index));
        else
            ++index;
    }
}

// Tells the page that nothing was chosen from the list or the picker that it has open. Until then it opens no other,
// also not for the document that it shows next.
void ZweipunktWebView::close_pickers_of_page()
{
    for (auto const& request : m_open_requests) {
        if (request.kind == RequestKind::Select && m_select_dropdown_request_id.has_value())
            select_dropdown_closed(m_select_dropdown_request_id.release_value(), {});
        else if (request.kind == RequestKind::FilePicker)
            file_picker_closed({});
        else if (request.kind == RequestKind::ColorPicker)
            color_picker_update({}, Web::HTML::ColorPickerUpdateState::Closed);
        else if (request.kind == RequestKind::DatePicker)
            date_picker_closed({});
    }
}

// Withdraws what a document asked. Permissions and external URLs are asked for the view, which ends those itself.
void ZweipunktWebView::withdraw_page_requests()
{
    for (auto kind : { RequestKind::Dialog, RequestKind::Select, RequestKind::FilePicker, RequestKind::ColorPicker, RequestKind::DatePicker })
        withdraw_requests(kind);
}

void ZweipunktWebView::handle_dialog_closed(JsonObject const& object)
{
    auto request = take_request(RequestKind::Dialog, object);
    if (!request.has_value())
        return;
    auto answer_to = echoed(object, "request"sv);
    // The answer to a control connection waits as that of a click does, for the time the message names.
    Optional<ZweipunktProtocol::ElementRequest> wait;
    if (ZweipunktServer::control_connection_of(answer_to).has_value())
        wait = MUST(ZweipunktProtocol::element_request_from("dialog_closed"sv, object));

    Optional<HeldUpWait> held_up;
    if (wait.has_value() && m_held_up_wait.has_value() && m_held_up_wait->dialog == request->id)
        held_up = m_held_up_wait.release_value();
    auto accepted = object.get_bool("accepted"sv).value_or(false);
    auto asked_before_unload = m_before_unload.has_value() && m_before_unload->request_id == request->id;
    if (asked_before_unload) {
        auto before_unload = m_before_unload.release_value();
        before_unload.on_complete(accepted);
    } else if (m_dialog_request_id == request->id) {
        Optional<Utf16String> prompt_response;
        if (auto text = object.get_string("text"sv); text.has_value())
            prompt_response = Utf16String::from_utf8(*text);
        else
            prompt_response = m_pending_prompt_text.value_or({});
        close_pending_dialog(accepted, move(prompt_response));
    }
    if (!wait.has_value())
        return;

    // What the dialog cut short for a click or an earlier dialog_closed is waited for again. A navigation that asked
    // whether the page may be left goes on or ends, and is waited for too.
    auto id = add_element_request(move(answer_to), "dialog_closed"sv, wait.release_value(), {});
    auto& element = m_element_requests.find(id)->value;
    if (held_up.has_value()) {
        if (held_up->click_missed) {
            finish_element_request(id, "the dialog was closed, but the click that it held up did not reach its element"_string);
            return;
        }
        element.loads_before = held_up->loads_before;
        element.requests_before = held_up->requests_before;
        // NB: The page may have opened the dialog with what it got from the network, and goes on from there.
        element.settles_again = true;
        element.input = held_up->input;
        element.input_page = held_up->input_page;
        if (held_up->click != 0 && !held_up->click_reported && held_up->page && held_up->page->is_open()) {
            element.click = held_up->click;
            element.asked = held_up->page;
            element.guards = move(held_up->guards);
        } else {
            element.awaits_load = true;
        }
    } else if (asked_before_unload) {
        element.awaits_load = true;
    }
    ask_about_element(id);
}

void ZweipunktWebView::handle_select_closed(JsonObject const& object)
{
    if (!take_request(RequestKind::Select, object).has_value())
        return;
    if (m_select_dropdown_request_id.has_value())
        select_dropdown_closed(m_select_dropdown_request_id.release_value(), object.get_u32("item"sv));
    confirm_answer("select_closed"sv, object);
}

void ZweipunktWebView::handle_file_picker_closed(JsonObject const& object)
{
    auto id = object.get_u64("id"sv);
    auto is_open = any_of(m_open_requests, [&](auto const& request) { return request.kind == RequestKind::FilePicker && request.id == id; });
    Vector<Web::HTML::SelectedFile> files;
    Vector<String> unread;
    if (auto paths = object.get_array("paths"sv); is_open && paths.has_value()) {
        paths->for_each([&](JsonValue const& path) {
            if (!path.is_string())
                return;
            auto file = create_selected_file(path.as_string().to_byte_string());
            if (file.is_error()) {
                unread.append(wire_formatted("cannot read {}: {}", path.as_string(), file.error()));
                return;
            }
            files.append(file.release_value());
        });
    }
    // A control connection that names a file that cannot be read is told so, and the picker stays open for another
    // answer. The client's user has chosen, and the page gets the files that can be read.
    if (auto answer_to = echoed(object, "request"sv); !unread.is_empty() && ZweipunktServer::control_connection_of(answer_to).has_value()) {
        send_error(unread.first(), move(answer_to));
        return;
    }
    if (!take_request(RequestKind::FilePicker, object).has_value())
        return;
    for (auto const& text : unread)
        send_error(text);
    file_picker_closed(move(files));
    confirm_answer("file_picker_closed"sv, object);
}

void ZweipunktWebView::handle_color_picker_closed(JsonObject const& object)
{
    if (!take_request(RequestKind::ColorPicker, object).has_value())
        return;

    Optional<Color> color;
    if (auto text = object.get_string("color"sv); text.has_value())
        color = Color::from_string(*text);
    color_picker_update(color, Web::HTML::ColorPickerUpdateState::Closed);
    confirm_answer("color_picker_closed"sv, object);
}

void ZweipunktWebView::handle_date_picker_closed(JsonObject const& object)
{
    if (!take_request(RequestKind::DatePicker, object).has_value())
        return;

    Optional<Utf16String> value;
    if (auto text = object.get_string("value"sv); text.has_value())
        value = Utf16String::from_utf8(*text);
    date_picker_closed(move(value));
    confirm_answer("date_picker_closed"sv, object);
}

void ZweipunktWebView::handle_permission_closed(JsonObject const& object)
{
    auto request = take_request(RequestKind::Permission, object);
    if (!request.has_value())
        return;

    m_permission_requests.remove(request->id);
    if (auto callback = m_permission_callbacks.take(request->id); callback.has_value()) {
        auto outcome = Web::Permissions::PromptOutcome::Dismissed;
        auto name = object.get_string("outcome"sv).value_or({});
        if (name == "allow_once"sv)
            outcome = Web::Permissions::PromptOutcome::AllowOnce;
        else if (name == "allow_always"sv)
            outcome = Web::Permissions::PromptOutcome::AllowAlways;
        else if (name == "deny"sv)
            outcome = Web::Permissions::PromptOutcome::Block;
        (*callback)(outcome);
    }
    confirm_answer("permission_closed"sv, object);
}

void ZweipunktWebView::handle_external_url_closed(JsonObject const& object)
{
    auto request = take_request(RequestKind::ExternalURL, object);
    if (!request.has_value())
        return;
    if (auto callback = m_external_url_callbacks.take(request->id); callback.has_value())
        (*callback)(object.get_bool("open"sv).value_or(false));
    confirm_answer("external_url_closed"sv, object);
}

void ZweipunktWebView::did_request_context_menu(ContextMenuRequest request)
{
    auto url_or_null = [](Optional<Web::HTML::PreparedNavigationDescriptor> const& navigation) -> JsonValue {
        if (navigation.has_value())
            return wire_text(navigation->url);
        return JsonValue {};
    };

    auto menu = message("context_menu"sv);
    menu.set("x"sv, request.widget_position.x());
    menu.set("y"sv, request.widget_position.y());
    menu.set("link_url"sv, url_or_null(request.link_navigation));
    menu.set("image_url"sv, JsonValue {});
    menu.set("image_mime_type"sv, JsonValue {});
    menu.set("media_url"sv, JsonValue {});
    menu.set("media"sv, JsonValue {});
    menu.set("selection"sv, string_or_null(request.selected_text));
    menu.set("editable"sv, request.is_editable);

    switch (request.kind) {
    case ContextMenuKind::Page:
        menu.set("kind"sv, "page"sv);
        break;
    case ContextMenuKind::Link:
        menu.set("kind"sv, "link"sv);
        break;
    case ContextMenuKind::Image:
        menu.set("kind"sv, "image"sv);
        menu.set("image_url"sv, url_or_null(request.navigation));
        menu.set("image_mime_type"sv, string_or_null(request.image_mime_type));
        break;
    case ContextMenuKind::Media:
        menu.set("kind"sv, "media"sv);
        menu.set("media_url"sv, url_or_null(request.navigation));
        if (request.media.has_value()) {
            JsonObject media;
            media.set("playing"sv, request.media->is_playing);
            media.set("muted"sv, request.media->is_muted);
            media.set("loop"sv, request.media->is_looping);
            media.set("controls"sv, request.media->has_user_agent_controls);
            menu.set("media"sv, move(media));
        }
        break;
    }
    send(menu);
}

void ZweipunktWebView::insert_clipboard_item(Web::Clipboard::SystemClipboardItem item)
{
    for (auto const& representation : item.system_clipboard_representations) {
        auto const* text = representation.data.get_pointer<ByteString>();
        if (representation.name != "text/plain"sv || !text)
            continue;
        auto clipboard = message("clipboard"sv);
        clipboard.set("text"sv, wire_text(*text));
        send(clipboard);
        break;
    }
    HeadlessWebView::insert_clipboard_item(move(item));
}

// What the page or the browser would open in a tab or window of its own gets a view when the client takes those.
// Otherwise it is not shown: the client learns the URL, and may open it in a view.
ViewImplementation* ZweipunktWebView::create_view_for_new_tab_or_window(IsPrivate is_private)
{
    if (auto* opened = m_server.open_view({}, *this, {}))
        return opened;
    auto* view = HeadlessWebView::create_view_for_new_tab_or_window(is_private);
    if (view)
        watch_blocked_popup(static_cast<HeadlessWebView&>(*view));
    return view;
}

void ZweipunktWebView::did_visit_page(URL::URL const& url, Optional<String> const& title, HistoryVisitTransition transition)
{
    m_server.history_store().record_visit(url, title, UnixDateTime::now(), transition);
}

void ZweipunktWebView::did_change_visited_page_title(URL::URL const& url, String const& title)
{
    m_server.history_store().update_title(url, title);
}

void ZweipunktWebView::watch_blocked_popup(HeadlessWebView& popup)
{
    auto popup_view_id = popup.view_id();

    popup.on_url_change = [this, popup_view_id](URL::URL const& url) {
        if (url != URL::about_blank())
            report_blocked_popup(popup_view_id, url);
    };

    // A window opened without a URL never gets one.
    auto timer = Core::Timer::create_single_shot(popup_url_timeout, [weak_this = make_weak_ptr<ZweipunktWebView>(), popup_view_id] {
        if (weak_this)
            weak_this->report_blocked_popup(popup_view_id, {});
    });
    timer->start();
    m_popup_timers.set(popup_view_id, move(timer));
}

void ZweipunktWebView::report_blocked_popup(u64 popup_view_id, Optional<URL::URL> const& url)
{
    auto timer = m_popup_timers.take(popup_view_id);
    if (!timer.has_value())
        return;
    // The timer may be the one whose callback this is.
    Core::deferred_invoke([timer = timer.release_value()] { });

    auto blocked = message("popup_blocked"sv);
    if (url.has_value())
        blocked.set("url"sv, wire_text(*url));
    else
        blocked.set("url"sv, JsonValue {});
    send(blocked);

    // Deferred, as the popup may be the view whose callback this is.
    Core::deferred_invoke([weak_this = make_weak_ptr<ZweipunktWebView>()] {
        if (weak_this)
            weak_this->close_child_web_views();
    });
}

}
