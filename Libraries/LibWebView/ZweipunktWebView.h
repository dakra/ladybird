/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/DoublyLinkedList.h>
#include <AK/HashMap.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/Time.h>
#include <AK/Vector.h>
#include <LibCore/Forward.h>
#include <LibGfx/Rect.h>
#include <LibWebCommon/HTML/CrossProcessId.h>
#include <LibWebCommon/UIEvents/MouseButton.h>
#include <LibWebView/HeadlessWebView.h>
#include <LibWebView/Options.h>
#include <LibWebView/ZweipunktFrameEncoder.h>
#include <LibWebView/ZweipunktProtocol.h>
#include <LibWebView/ZweipunktTransport.h>

namespace WebView {

class ZweipunktServer;

// A view whose page a client shows: frames go to the client as frame records, the client's control messages become
// input and commands, and what a browser window would ask its user goes to the client as requests it answers.
class WEBVIEW_API ZweipunktWebView final : public HeadlessWebView {
public:
    static NonnullOwnPtr<ZweipunktWebView> create(Core::AnonymousBuffer theme, Web::DevicePixelSize, double device_pixel_ratio, ZweipunktServer&, u32 id, Optional<CanonicalTraversable&> = {});
    virtual ~ZweipunktWebView() override;

    u32 id() const { return m_id; }

    // The view as a welcome or view_created message describes it.
    JsonObject description() const;

    // A client that just finished its handshake knows nothing of the view: it gets the state, every request still
    // waiting for an answer, the console messages that came without a client while the console was on, and a whole
    // frame.
    void client_changed();
    void client_went_away();
    // Nobody waits for the answers to what the connection asked any more.
    void control_connection_closed(u64 connection) { drop_requests_from(connection); }
    // The view of a control connection is hidden until the client shows it.
    void hide_from_client() { m_visible_to_client = false; }
    bool is_visible_to_client() const { return m_client_knows_view && m_visible_to_client; }
    // NB: The page of a view with an owner is visible to its scripts while no client shows the view.
    virtual bool is_shown_to_a_user() const override { return !m_owner.has_value() || is_visible_to_client(); }
    // The dialog that the page waits in, as the client was asked about it, or null.
    JsonValue open_dialog_message() const;
    // How the load of the page that the view shows ended: the reason when the browser's error page stands in for it,
    // and the status of its response when it was made from one.
    Optional<String> load_error() const;
    Optional<u16> response_status() const;
    // How the view is, for an answer to a control connection, which gets no state messages.
    void add_state_to(JsonObject&) const;
    // The client cannot map the segment of this view, or of another one: frames take the stream from now on.
    void client_cannot_use_shared_memory();
    void client_stopped_using_shared_memory();

    // The view was waiting for its turn to send a frame on the connection, and may ask again.
    void did_get_turn_to_send() { schedule_frame_flush(); }
    // The client has read some of what it was sent.
    void connection_wrote() { send_held_messages(); }

    using HeadlessWebView::viewport_size;
    // How many device pixels the viewport has.
    i64 viewport_area() const { return static_cast<i64>(m_viewport_size.width().value()) * m_viewport_size.height().value(); }

    // The client asked for the view to close, or its page did: what the client waits for is answered first.
    void will_close()
    {
        fail_pending_requests("the view is closed"sv);
        fail_pending_screenshot("the view is closed"sv);
        fail_element_requests("the view is closed"sv);
    }

    // A window whose first navigation is a download has nothing to show, and closes.
    bool closes_for_download() const { return m_opener.has_value() && !m_active_document_id.has_value(); }
    void did_start_download();
    // The page, or a window that it opened and that closed for it, began the download.
    void did_begin_download(u64 download);
    // A window that the page, or a window it opened, opened without a view, until it is closed.
    bool has_hidden_window(ViewImplementation const& view) const
    {
        for (auto const& child : m_child_web_views) {
            if (child.ptr() == &view)
                return true;
        }
        return false;
    }
    void did_get_opened_by(u32 opener) { m_opener = opener; }
    // The view whose page opened this one, which may be closed by now.
    Optional<u32> opener() const { return m_opener; }
    // The name of the control connection that made the view, or that made the one whose page opened it.
    void set_owner(Optional<String> owner);
    Optional<String> const& owner() const { return m_owner; }
    // What the page did with a window that it asked for: the answers to the messages that wait tell it.
    void did_open_view(u32 view);
    void did_refuse_window(String reason);

    void handle_message(StringView type, JsonObject const&);

private:
    enum class RequestKind : u8 {
        Dialog,
        Select,
        FilePicker,
        ColorPicker,
        DatePicker,
        Permission,
        ExternalURL,
    };

    // Something the page asks that has yet to be answered, and whether the client that is connected was sent it.
    struct OpenRequest {
        u64 id { 0 };
        RequestKind kind { RequestKind::Dialog };
        JsonObject message;
        bool client_is_asked { false };
    };

    struct BeforeUnload {
        u64 request_id { 0 };
        Function<void(bool)> on_complete;
    };

    enum class PendingRequestKind : u8 {
        Selection,
        Eval,
        Completion,
        Source,
    };

    // A message of the client with a request, which the page it was passed on to has yet to answer.
    struct PendingRequest {
        PendingRequestKind kind { PendingRequestKind::Selection };
        JsonValue request;
        NonnullRefPtr<WebContentPage> page;
        RefPtr<Core::Timer> timeout;
    };

    struct PendingScreenshot {
        JsonValue request;
        Optional<ByteString> path;
        RefPtr<WebContentPage> page;
        bool of_element { false };
        // The size of what the window shows, when that is all the screenshot is to have of a bitmap.
        Optional<Gfx::IntSize> visible_size {};
    };

    // A click, fill, wait_for or screenshot of an element. The page is asked again while something is in the way,
    // until the time is over, also when it goes to another document. A wait_for_load is one too, and so is the answer
    // of a control connection to a dialog or to what else the page asks, which waits as a click does once the page has
    // the answer.
    struct ElementRequest {
        JsonValue request;
        String type;
        // What names the element: a selector or a ref. A request_snapshot may have neither.
        Optional<String> selector;
        Optional<u64> ref;
        String text;
        // The key of a press, and what is held with it.
        ZweipunktProtocol::Key key {};
        Web::UIEvents::KeyModifier modifiers { Web::UIEvents::KeyModifier::Mod_None };
        // The keys that type the text of a fill with keys.
        Vector<ZweipunktProtocol::Key> keys;
        // The part of the outline that a request_snapshot asks for.
        u64 offset { 0 };
        u64 limit { 0 };
        Optional<ByteString> path;
        AK::Duration time;
        RefPtr<Core::Timer> timeout;
        RefPtr<Core::Timer> retry;
        // The question the page was asked and has yet to answer, the click it guards, or the last input event of a
        // press, until the page has handled it and run the tasks that it queued.
        u64 question { 0 };
        u64 click { 0 };
        u64 input { 0 };
        // The page that the keys of a press went to.
        RefPtr<WebContentPage> input_page {};
        RefPtr<WebContentPage> asked {};
        // The pages that are yet to be asked in this round of looking for the element, and what was in the way in
        // those that were: each page that hosts a document of the view is asked, that of the top-level document
        // first, until one has the element.
        Vector<NonnullRefPtr<WebContentPage>> pages_to_ask {};
        // Before the pages are asked, each tells which frames in its documents do not show, of those whose documents
        // other processes host, and tells those processes where the others are: the pages that are yet to, whether
        // the page that is asked is one, and the frames that do not show.
        Vector<NonnullRefPtr<WebContentPage>> pages_to_place_frames {};
        bool places_frames { false };
        // The retry timer runs for the page that is asked: when it fires, the page did not answer in time.
        bool has_grace { false };
        // The page is asked whether it has the element, before it is told what to do with it.
        bool finds { false };
        HashTable<Web::HTML::CrossProcessId> hidden_frames {};
        String obstacle_of_round {};
        // The pages that guard the click: the one that has the element, which was asked, and those of the documents
        // around the frame that the element is in.
        Vector<NonnullRefPtr<WebContentPage>> guards {};
        // The frames around the element that other processes host and that are yet to be scrolled into view, the
        // outermost first, each with the page of the document around it. A page that has the element in such a frame
        // knows where the frame is once they have, and is asked again then.
        struct FrameToShow {
            NonnullRefPtr<WebContentPage> around;
            Web::HTML::CrossProcessId frame;
        };
        Vector<FrameToShow> frames_to_show {};
        RefPtr<WebContentPage> page_with_element {};
        bool has_shown_frames { false };
        // The refs that the page that is asked may give, while it has yet to tell which it gave.
        struct RunOfRefs {
            u64 first { 0 };
            u64 count { 0 };
        };
        Optional<RunOfRefs> kept_refs {};
        // The outline of a request_snapshot from its first part on, while the pages that host the documents of its
        // frames are asked for theirs: the frame that is asked for, the page that gave each part, and the frames that
        // were asked for.
        struct Outline {
            Vector<ZweipunktProtocol::OutlinePart> parts;
            Vector<NonnullRefPtr<WebContentPage>> hosts;
            HashTable<Web::HTML::CrossProcessId> asked_for;
            size_t part { 0 };
            size_t frame { 0 };
            // What lies over the page.
            Optional<String> covered_by {};
        };
        Optional<Outline> outline {};
        // The loads the view had begun when the click or other input was sent: the load of a document that had begun
        // by then is not waited for. With none, any load is.
        Optional<u64> loads_before {};
        // The requests the view had counted then: those that the page has made since are waited for, until
        // input_over_at is too long ago. With none, no request is: the view shows another document, or the wait
        // took too long.
        Optional<u64> requests_before {};
        // When the page had handled the input and no load was under way: what the answer waits for from then on is
        // what the page began with the input.
        Optional<MonotonicTime> input_over_at {};
        // The document is to run its tasks once more before the answer: it may ask the network for something then,
        // or has what it asked for.
        bool settles_again { false };
        // The answer says that the page was not done with what the input began.
        bool is_unsettled { false };
        // The page has yet to run the tasks that an answer to what it asked has queued.
        bool awaits_tasks { false };
        // What is left to wait for is a load.
        bool awaits_load { false };
        bool waited_for_load { false };
        // What was in the way the last time the page answered.
        String obstacle {};
        // What lies over an element that is covered, when the page told it.
        Optional<String> covered_by {};
        // The views that the page has opened since the click or the fill was sent or the dialog answered, and why it got
        // no view for a window.
        Vector<u32> opened {};
        Optional<String> popup_blocked {};
        // The downloads that the page has begun since then, or since a wait_for_load came, for which the answer to a
        // control connection waits.
        Vector<u64> downloads {};
    };

    // An element a hint session labels, in the process hosting its document.
    struct HintTarget {
        NonnullRefPtr<WebContentPage> page;
        Web::UniqueNodeID node { 0 };
    };

    // The labels the client asked for. Each process hosting a document of the tab finds what can be clicked in its
    // documents and draws the labels there.
    struct HintSession {
        u64 serial { 0 };
        u64 id { 0 };
        String alphabet;
        u64 collection_request { 0 };
        // The processes asked, and those yet to answer.
        Vector<NonnullRefPtr<WebContentPage>> pages;
        Vector<WebContentPage*> pages_to_answer;
        Vector<ZweipunktProtocol::HintAnswerFromProcess> answers;
        Vector<HintTarget> targets;
        Vector<String> labels;
        bool listed { false };
        String prefix;
        RefPtr<Core::Timer> timeout;
        // Started once the process of the top-level document answered, for the others to follow.
        RefPtr<Core::Timer> grace;
    };

    // An activation a process was asked to prepare, which only that process answers, once.
    struct HintActivation {
        u64 session_id { 0 };
        NonnullRefPtr<WebContentPage> page;
        Web::UniqueNodeID node { 0 };
        MonotonicTime deadline;
    };

    // A click on its way: the processes guarding it, of which the one hosting the element says when it is done.
    struct HintClick {
        u64 session_id { 0 };
        Vector<NonnullRefPtr<WebContentPage>> pages;
        NonnullRefPtr<WebContentPage> element_page;
        MonotonicTime deadline;
    };

    enum class HintSessionEnd : u8 {
        // The client ended it, or is gone: the processes remove the labels.
        Silently,
        // Another document is active, the page closed its view, or a process did not answer in time or usably: the
        // client is told, and the processes remove what is left of the labels.
        Cancelled,
    };

    ZweipunktWebView(Core::AnonymousBuffer theme, Web::DevicePixelSize, double device_pixel_ratio, ZweipunktServer&, u32 id);

    // ^ViewImplementation
    virtual void did_accept_presented_backing_store(i32 bitmap_id, Gfx::IntRect damage_rect) override;
    virtual void did_change_state() override;
    virtual void prepare_page_for_navigable(WebContentPage&) override;
    virtual void update_zoom() override;
    virtual void did_request_context_menu(ContextMenuRequest) override;
    virtual void insert_clipboard_item(Web::Clipboard::SystemClipboardItem) override;
    virtual ViewImplementation* create_view_for_new_tab_or_window(IsPrivate) override;
    virtual void did_receive_screenshot(Badge<ViewImplementation>, Gfx::ShareableBitmap const&) override;
    virtual void did_visit_page(URL::URL const&, Optional<String> const& title, HistoryVisitTransition) override;
    virtual void did_change_visited_page_title(URL::URL const&, String const& title) override;

    JsonObject message(StringView type) const;
    void send(JsonObject const&);
    // Sends a message that says only how something is now. The view has one batch of these on the connection at a
    // time, and adds none while the connection is behind; meanwhile the latest of each type is held back.
    void send_latest(JsonObject);
    void send_held_messages();
    // An error that answers a message of the client has the message's request.
    void send_error(StringView text, JsonValue request = {});
    // Tells the control connection that sent the message that it is done. The client sees what its commands do.
    void confirm_command(JsonObject const&);
    // The page closed its view, or never showed anything in it.
    void close_for_page();

    void schedule_state();
    void send_state();
    void resend_input_method_state();
    void update_visibility();
    // Ends a frame that was being sent in bands; the view's next frame is a whole one.
    void stop_sending_frame();
    void release_hidden_frame_buffers();

    void schedule_frame_flush();
    void flush_frame();
    ErrorOr<void> send_frame(Gfx::Bitmap const&, Gfx::IntSize frame_size, double device_pixel_ratio);
    // Returns whether the frame went into a segment the client has yet to see a frame in.
    ErrorOr<bool> write_frame_to_shared_memory(Gfx::Bitmap const&, Gfx::IntSize frame_size, Gfx::IntRect, bool whole_frame);
    void handle_frame_ack(JsonObject const&);

    void set_viewport(JsonObject const&);
    void handle_mouse(JsonObject const&);
    void handle_key(JsonObject const&);
    void handle_history(JsonObject const&);
    void handle_load(JsonObject const&);
    void handle_find(JsonObject const&);
    void handle_edit(JsonObject const&);
    void handle_paste(JsonObject const&);
    void handle_request_selection(JsonObject const&);
    // Keeps the request of a message until the page answers or the message's time is over, which it is then told with
    // the text before the time. Returns the id to ask the page with, or nothing for a message that cannot be passed on.
    Optional<u64> add_pending_request(PendingRequestKind, JsonValue request, AK::Duration timeout, StringView timeout_text);
    // NB: An answer may come after the timeout, and only the page that was asked may give it.
    Optional<PendingRequest> take_pending_request(PendingRequestKind, WebContentPage const&, u64 request_id);
    void handle_eval(JsonObject const&);
    void did_evaluate_script(WebContentPage&, u64 request_id, bool threw, String const& json_or_message);
    void handle_complete(JsonObject const&);
    void handle_request_source(JsonObject const&);
    void handle_request_console(JsonObject const&);
    void handle_request_network(JsonObject const&);
    void did_get_document_source(WebContentPage&, u64 request_id, bool failed, String const& source_or_message);
    void fail_pending_requests(StringView text);
    void fail_requests_that_a_dialog_holds_up();
    // Forgets what a control connection asked for, or without one the client.
    void drop_requests_from(Optional<u64> control_connection);
    void handle_element_request(StringView type, JsonObject const&);
    u64 add_element_request(JsonValue request, StringView type, ZweipunktProtocol::ElementRequest, Optional<ByteString> path);
    // Begins a round of looking for the element, or looks at what the message waits for.
    void ask_about_element(u64 id);
    void ask_next_page_about_element(u64 id);
    // What the retry timer of a request does.
    void retry_element_request(u64 id);
    // The frames whose documents the page hosts and in which nothing shows: those that the pages told of, and the
    // frames in them.
    Vector<Web::HTML::CrossProcessId> hidden_frames_of(ElementRequest const&, WebContentPage const&) const;
    // The pages that host the documents of the view, that of the top-level document first.
    Vector<NonnullRefPtr<WebContentPage>> pages_with_documents() const;
    bool hosts_a_document(WebContentPage const&) const;
    // Sends the page the question of the request: whether it has the element, or what to do with it.
    void act_on_element_of(ElementRequest&, WebContentPage&);
    void show_next_frame(u64 id);
    void ask_for_next_frame_of_outline(u64 id);
    void finish_outline(u64 id);
    static String element_error(ElementRequest const&, StringView obstacle);
    bool load_is_under_way(Optional<u64> loads_before = {}) const;
    bool awaits_requests(ElementRequest&);
    Optional<u64> dialog_that_holds_the_page_up() const;
    Optional<String> download_under_way(ElementRequest const&) const;
    // NB: A page that did not answer in time is taken to have answered with nothing.
    void did_act_on_element(WebContentPage&, u64 question, JsonValue const&, bool in_time = true);
    void element_request_timed_out(u64 id);
    // Sends the error, or else the answer, which is a done when none is given. A status goes into the answer.
    void finish_element_request(u64 id, Optional<String> error, Optional<u16> status = {}, Optional<JsonObject> answer = {});
    void fail_element_requests(StringView text);
    // A click that a page prepared at a point of a local root that it hosts: where it is in the viewport, and what
    // guards it, which is the page for its element and each page of a document around the root for the frame that the
    // click goes on into.
    struct ClickGuard {
        NonnullRefPtr<WebContentPage> page;
        Optional<Web::UniqueNodeID> element;
        Optional<Web::HTML::CrossProcessId> frame;
        Optional<Web::HTML::CrossProcessId> root;
    };
    struct PreparedClick {
        Gfx::IntPoint position;
        Vector<ClickGuard> guards;
    };
    // NB: None for an answer that names a root that the page does not host, or a point out of the viewport.
    Optional<PreparedClick> prepared_click(WebContentPage&, JsonObject const& answer, Web::UniqueNodeID element) const;
    // Clicks the primary button at the point in the viewport, once the guards of the click know its events.
    void click_guarded(Gfx::IntPoint, Function<void(Vector<u64> event_ids)> const& guard);
    void handle_screenshot(JsonObject const&);
    // The view renders while a screenshot is pending, also when it is hidden.
    void set_pending_screenshot(PendingScreenshot);
    // Asks the Compositor for a screenshot that the page, which hosts a document of the view, is then sent the request
    // for, and that did_take_screenshot() is called with.
    Compositing::ScreenshotRequestId request_screenshot_of(WebContentPage&);
    void did_take_screenshot(Gfx::ShareableBitmap const&);
    Optional<PendingScreenshot> take_pending_screenshot();
    void fail_pending_screenshot(StringView text);
    void save_screenshot(PendingScreenshot const&, Gfx::Bitmap const&);

    void handle_hints(JsonObject const&);
    void handle_hints_narrow(JsonObject const&);
    void handle_hints_end(JsonObject const&);
    HintSession* hint_session_named_by(JsonObject const&);
    void send_hint_error(StringView text, JsonValue id);
    void did_collect_hints(WebContentPage&, u64 request_id, JsonValue const&);
    void list_hints();
    void send_hints_list(JsonArray items, bool truncated);
    void end_hint_session(HintSessionEnd, Optional<size_t> activate = {});
    void did_prepare_hint_activation(WebContentPage&, u64 request_id, JsonValue const&);
    void did_finish_hint_activation(WebContentPage&, u64 request_id, bool clicked);

    // Asks the client, unless the request does not fit a record.
    Optional<u64> open_request(RequestKind, JsonObject);
    // Asks the client about an alert, a confirmation or a prompt. One that cannot be asked is closed for the page.
    bool open_dialog(Web::PendingDialog, JsonObject);
    void close_pending_dialog(bool accepted, Optional<Utf16String> prompt_response);
    bool asks_client(RequestKind) const;
    void ask_client_what_is_open();
    void close_pickers_of_page();
    Optional<OpenRequest> take_request(RequestKind, JsonObject const& answer);
    void confirm_answer(StringView type, JsonObject const& answer);
    void withdraw_request(OpenRequest const&);
    void withdraw_requests(RequestKind);
    void withdraw_page_requests();

    void handle_dialog_closed(JsonObject const&);
    void handle_select_closed(JsonObject const&);
    void handle_file_picker_closed(JsonObject const&);
    void handle_color_picker_closed(JsonObject const&);
    void handle_date_picker_closed(JsonObject const&);
    void handle_permission_closed(JsonObject const&);
    void handle_external_url_closed(JsonObject const&);

    void watch_blocked_popup(HeadlessWebView&);
    void report_blocked_popup(u64 popup_view_id, Optional<URL::URL> const&);

    ZweipunktServer& m_server;
    u32 m_id { 0 };

    // Whether a client has been told of the view, in a welcome or a view_created message. Until then nothing about the
    // view is sent.
    bool m_client_knows_view { false };
    Optional<u32> m_opener;
    Optional<String> m_owner;
    // Whether the client wants the view shown, as it last said with set_visibility.
    bool m_visible_to_client { true };
    // Whether the page renders and is visible to its scripts.
    bool m_renders { false };

    bool m_state_scheduled { false };
    String m_last_sent_state;
    Vector<JsonObject> m_held_messages;
    u64 m_end_of_sent_latest_messages { 0 };
    String m_last_sent_input_method_state;
    Optional<Gfx::Color> m_last_sent_background_color;

    bool m_frame_flush_scheduled { false };
    bool m_frame_needs_full { true };
    bool m_frame_in_flight { false };
    u32 m_frame_seq { 0 };
    Optional<Gfx::IntRect> m_pending_damage;
    // What is left to send of a frame too large for one record.
    Optional<Gfx::IntRect> m_remaining_bands;
    Gfx::IntSize m_last_sent_frame_size;
    ZweipunktFrameEncoder m_frame_encoder;

    OwnPtr<ZweipunktSharedFrameBuffer> m_shared_frame_buffer;
    // The segment the client read frames from before the current one, which lasts until the client has a frame in
    // the current one.
    OwnPtr<ZweipunktSharedFrameBuffer> m_retired_shared_frame_buffer;
    Gfx::IntSize m_shared_frame_size;

    Web::UIEvents::MouseButton m_held_mouse_buttons { Web::UIEvents::MouseButton::None };
    int m_click_count { 1 };

    String m_find_query;

    // A message that the console of a page of the view output.
    struct ConsoleMessage {
        StringView level;
        String text;
        UnixDateTime time;
        // The URL of the page that the view showed then.
        String url;
        // Where the script was, for an error that was thrown and a trace.
        Optional<String> file;
        Optional<size_t> line;
        Optional<size_t> column;

        size_t size() const
        {
            return text.byte_count() + url.byte_count() + file.map([](auto const& file) { return file.byte_count(); }).value_or(0);
        }
    };
    void keep_console_message(ConsoleMessage);
    // A request of the page that has not ended.
    struct PageRequest {
        // Its method and URL.
        String text;
        // Whether it has no initiator type, as when the parser asks ahead of the element that needs the answer.
        bool asked_ahead { false };
    };
    void forget_requests_of_another_page();
    void keep_failed_request(PageRequest const&, StringView how);
    void send_to_client(ConsoleMessage const&);
    void send_kept_console_messages_to_client();

    // Whether the client takes the console's messages as they come.
    bool m_console_enabled { false };
    // The latest messages of the console. A message has the number of messages that came up to it as its number, so
    // the last one has m_console_message_count.
    DoublyLinkedList<ConsoleMessage> m_console_messages;
    size_t m_console_bytes { 0 };
    u64 m_console_message_count { 0 };
    u64 m_console_error_count { 0 };
    // The number of the last message that a client has been sent.
    u64 m_console_messages_sent_to_client { 0 };
    // By the number that the process of the page gave the request, the oldest first.
    OrderedHashMap<u64, PageRequest> m_page_requests;

    // A request that a page of the view made of the network.
    struct NetworkRequest {
        String method;
        String url;
        // What asked for it, when the page tells.
        Optional<String> initiator;
        UnixDateTime time;
        MonotonicTime began { MonotonicTime::now() };
        // The URL of the page that the view showed then.
        String page;
        Optional<u32> status;
        Optional<String> reason;
        Optional<String> mime;
        Requests::CacheState cache_state { Requests::CacheState::NotCached };
        // Once it is over: the bytes of the body of the response, the milliseconds it took, and why it failed.
        bool is_over { false };
        u64 size { 0 };
        i64 duration { 0 };
        Optional<String> error;
        // The headers and the first part of each body, of a request of a view with an owner.
        bool keeps_content { false };
        Vector<HTTP::Header> request_headers;
        Vector<HTTP::Header> response_headers;
        ByteBuffer request_body;
        ByteBuffer body;
        bool request_body_is_cut { false };
        bool body_is_cut { false };

        size_t bytes() const;
        void drop_content();
    };
    void did_start_network_request(u64 request_id, URL::URL const&, ByteString const& method, Vector<HTTP::Header> const&, ReadonlyBytes body, Optional<String> const& initiator);
    void did_receive_network_response(u64 request_id, u32 status, Optional<String> const& reason, Vector<HTTP::Header> const&, Requests::CacheState);
    void did_receive_network_response_body(u64 request_id, ReadonlyBytes);
    void did_end_network_request(u64 request_id, u64 size, Optional<Requests::NetworkError> const&);
    // Changes a request that has not ended, and keeps count of the bytes that the requests of the view take.
    void change_network_request(u64 request_id, Function<void(NetworkRequest&)> const&);
    JsonObject network_request_entry(u64 number, NetworkRequest const&, String const& url_of_view) const;

    // The latest requests of the pages of the view. A request has the number of requests that began up to it as its
    // number, so the last one has m_network_request_count.
    OrderedHashMap<u64, NetworkRequest> m_network_requests;
    size_t m_network_bytes { 0 };
    u64 m_network_request_count { 0 };
    // The requests that have not ended, by the number that the process of the page gave them, the oldest first.
    OrderedHashMap<u64, u64> m_network_requests_under_way;
    MonotonicTime m_network_request_ended { MonotonicTime::now() };
    // The requests of the document that failed when the parser asked ahead, the oldest first.
    OrderedHashTable<String> m_requests_failed_ahead;
    // The page that made them.
    WebContentPage const* m_page_of_requests { nullptr };
    HashMap<u64, PendingRequest> m_pending_requests;
    HashMap<u64, ElementRequest> m_element_requests;
    // The least ref that no answer about the view has given an element: a page gives none below it, so that the refs of
    // the pages that the view has shown are all different. A page that is asked for an outline, or for a click or a
    // hover, which can tell what covers the element, has a run of refs from there on to itself, and those that it did
    // not give are the next ones again, unless another page was asked meanwhile.
    u64 m_next_ref { 1 };
    u64 keep_refs_for_answer(ElementRequest&, u64 count);
    void did_give_refs(ElementRequest::RunOfRefs, u64 next_ref);
    // What a click, a fill or a dialog_closed still waited for when a dialog held the page up and it was answered: its
    // click, or none when the page had reported it, with what the page has reported since, and the load and the requests
    // after it. The dialog_closed of a control connection that answers the dialog goes on waiting for it.
    struct HeldUpWait {
        u64 dialog { 0 };
        u64 click { 0 };
        RefPtr<WebContentPage> page;
        Vector<NonnullRefPtr<WebContentPage>> guards;
        Optional<u64> loads_before;
        Optional<u64> requests_before {};
        bool click_reported { false };
        bool click_missed { false };
        // The last input event of a press that the dialog holds up, and the page that it went to.
        u64 input { 0 };
        RefPtr<WebContentPage> input_page {};
    };
    Optional<HeldUpWait> m_held_up_wait;
    MonotonicTime m_dialog_opened_at { MonotonicTime::now() };
    RefPtr<Core::Timer> m_dialog_grace_timer;
    u64 m_loads_begun { 0 };
    // The screenshot that the page has been asked for.
    Optional<PendingScreenshot> m_pending_screenshot;
    // The page's request for the select dropdown that the client was asked about.
    Optional<u64> m_select_dropdown_request_id;

    Vector<OpenRequest> m_open_requests;
    // The request that the alert, confirmation or prompt the page waits in was asked with.
    Optional<u64> m_dialog_request_id;
    Optional<BeforeUnload> m_before_unload;
    Optional<Web::HTML::CrossProcessId> m_active_document_id;
    HashMap<u64, PermissionPromptCallback> m_permission_callbacks;
    HashMap<u64, PermissionPromptRequest> m_permission_requests;
    HashMap<u64, Function<void(bool)>> m_external_url_callbacks;

    HashMap<u64, NonnullRefPtr<Core::Timer>> m_popup_timers;

    Optional<HintSession> m_hint_session;
    u64 m_next_hint_session_serial { 1 };
    HashMap<u64, HintActivation> m_hint_activations;
    HashMap<u64, HintClick> m_hint_clicks;
};

}
