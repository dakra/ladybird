/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Badge.h>
#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/HashMap.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/NonnullOwnPtr.h>
#include <AK/Optional.h>
#include <AK/Vector.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibWebCommon/PixelUnits.h>
#include <LibWebView/Export.h>
#include <LibWebView/FileDownloader.h>
#include <LibWebView/Forward.h>
#include <LibWebView/HistoryStore.h>
#include <LibWebView/Options.h>
#include <LibWebView/ZweipunktFrameTurns.h>
#include <LibWebView/ZweipunktTransport.h>

namespace WebView {

class ZweipunktWebView;

// The server zweipunkt: one client at a time on a transport, and the views it shows. The server keeps running, and the
// views keep their pages, while no client is connected.
class WEBVIEW_API ZweipunktServer final : public FileDownloaderObserver {
public:
    AK_ALLOC_WITH_KMALLOC;

    static constexpr size_t default_maximum_views = 16;
    static constexpr size_t maximum_maximum_views = 64;

    static ErrorOr<NonnullOwnPtr<ZweipunktServer>> create(Core::AnonymousBuffer theme, BrowserOptions const&);
    virtual ~ZweipunktServer() override;

    // Whether a client has finished its handshake, so that it can be sent messages and frames.
    bool has_ready_client() const { return m_transport->has_client() && m_client.hello_done; }
    bool client_accepts_zstd() const { return m_client.accepts_zstd; }
    bool client_uses_shared_memory() const { return m_client.uses_shared_memory; }

    // A message that does not fit a record is dropped, which this reports.
    bool send(JsonObject const&);
    void send_record(ByteBuffer&&);
    void send_error(Optional<u32> view, StringView text, JsonValue request = {});
    // The control connection that a message with this request came from, which its answer goes to, or nothing for one
    // of the client.
    static Optional<u64> control_connection_of(JsonValue const& request);

    // The directory a download of the view's page is saved in, without asking the client: the one its hello named,
    // else the user's downloads directory. When that is no directory the client is told so, and there is none.
    static Optional<ByteString> download_directory(StringView name, ViewImplementation const*);
    // The name of one of the downloads that is in progress.
    // NB: A paused one is waited for by nobody, as only the client's user lets it go on.
    Optional<String> download_under_way(ReadonlySpan<u64> downloads) const;

    // The pages the views visit, in the History database of the profile.
    HistoryStore& history_store() { return *m_history_store; }
    // Forgets the pages visited since then, when the server runs.
    static void remove_history_since(UnixDateTime);

    // The views take turns sending frames on the connection, as ZweipunktFrameTurns describes. A view that may not send
    // now is told when to ask again. A turn that was given is ended, whatever the view did with it.
    bool begin_frame_turn(ZweipunktWebView&);
    void end_frame_turn(ZweipunktWebView&, bool between_bands);
    void stop_waiting_for_frame_turn(ZweipunktWebView&);
    void stop_sending_frames(ZweipunktWebView&);

    // Whether the connection holds at least the budget of unread bytes. The views are told whenever the client reads.
    bool connection_is_behind() const;
    // Whether the client has read the stream up to a position that end_of_stream() gave.
    bool client_has_read(u64 position) const { return m_transport->written_bytes() >= position; }
    u64 end_of_stream() const { return m_transport->end_of_stream(); }

    // The viewport area the view can have, with what the other views have.
    i64 viewport_area_left_for(ZweipunktWebView const*) const;

    // Request ids and screenshot names are the server's, so that those of different views differ.
    u64 next_request_id() { return m_next_request_id++; }
    u64 next_screenshot_number() { return ++m_screenshots_taken; }

    void view_did_close(Badge<ZweipunktWebView>, u32 view_id);

    // A view for a window a page of the opener opens, on the traversable the engine made for it, or for a tab, without
    // a traversable. Returns null, making no view, unless the client takes views that pages open, the server has fewer
    // than its maximum of views, and the other views leave room for one of the opener's size.
    ZweipunktWebView* open_view(Badge<ZweipunktWebView>, ZweipunktWebView& opener, Optional<CanonicalTraversable&>);

private:
    struct ClientState {
        bool hello_done { false };
        bool accepts_zstd { false };
        bool uses_shared_memory { false };
        bool takes_popups { false };
    };

    // What a control connection said of itself in its first control_hello.
    struct ControlClient {
        String name;
        bool has_own_views_only { false };
    };

    ZweipunktServer(Core::AnonymousBuffer theme, NonnullOwnPtr<ZweipunktTransport>, size_t maximum_views, NonnullOwnPtr<HistoryStore>);

    void handle_control(JsonObject const&);
    void handle_hello(JsonObject const&);
    // What the answers to hello and control_hello have in common.
    JsonObject welcome() const;
    void handle_control_connection_message(u64 connection, JsonObject const&);
    void handle_request_views(JsonObject const&);
    void handle_request_downloads(JsonObject const&);
    void handle_create_view(JsonObject const&);
    void handle_close_view(JsonObject const&);

    // ^FileDownloaderObserver
    virtual void download_added(FileDownloader::Download const&) override;
    virtual void download_updated(FileDownloader::Download const&) override;
    virtual void download_removed(u64 id, IsPrivate) override;
    JsonObject download_description(FileDownloader::Download const&) const;
    void add_downloads_to(JsonObject&, u32 view) const;
    void did_name_downloads_of(u32 view);
    void handle_download_command(StringView type, JsonObject const&);

    void handle_request_browsing_history(JsonObject const&);

    ZweipunktWebView* view_with_id(Optional<u32>);
    // Whether the sender of the request has the view: a control connection that asked for its own views has those of
    // its name.
    bool reaches(JsonValue const& request, ZweipunktWebView const&) const;
    ZweipunktWebView* view_of(ViewImplementation const*);
    ZweipunktWebView& create_view(Web::DevicePixelSize, double device_pixel_ratio, Optional<CanonicalTraversable&> = {});
    void remove_view(u32 view_id);
    void connection_wrote();
    void client_went_away();
    void shut_down();

    Core::AnonymousBuffer m_theme;
    NonnullOwnPtr<ZweipunktTransport> m_transport;
    // NB: The views record their visits here until they are destroyed.
    NonnullOwnPtr<HistoryStore> m_history_store;
    size_t m_maximum_views { default_maximum_views };
    Vector<NonnullOwnPtr<ZweipunktWebView>> m_views;
    // The views their pages closed, which go once the callbacks they are closed from have returned.
    Vector<NonnullOwnPtr<ZweipunktWebView>> m_closing_views;
    u32 m_next_view_id { 1 };
    ZweipunktFrameTurns m_frame_turns;
    u64 m_next_request_id { 1 };
    u64 m_screenshots_taken { 0 };
    ClientState m_client;
    HashMap<u64, ControlClient> m_control_clients;
    // The directory for downloads that the last hello named, which stays when its client goes away.
    Optional<ByteString> m_download_directory;
    // Where a download is from: the view whose page began it and that view's owner, and the view whose answers to a
    // control connection name it, which is the view whose page opened a window that closed for the download. The
    // answers name a download while it is not over, and once when it is.
    struct DownloadOrigin {
        u32 view { 0 };
        u32 named_for { 0 };
        Optional<String> owner;
        bool was_named_as_over { false };
    };
    // The view whose page asked where to save the download that is added next, and where the downloads are from.
    Optional<u32> m_view_of_next_download;
    HashMap<u64, DownloadOrigin> m_download_origins;
    Vector<int> m_signal_handler_ids;
};

}
