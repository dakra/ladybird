/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/JsonArray.h>
#include <AK/StringBuilder.h>
#include <LibCore/EventLoop.h>
#include <LibCore/StandardPaths.h>
#include <LibDatabase/Database.h>
#include <LibFileSystem/FileSystem.h>
#include <LibWebView/Application.h>
#include <LibWebView/FaviconStore.h>
#include <LibWebView/URL.h>
#include <LibWebView/ZweipunktProtocol.h>
#include <LibWebView/ZweipunktServer.h>
#include <LibWebView/ZweipunktVersion.h>
#include <LibWebView/ZweipunktWebView.h>

#include <signal.h>
#include <string.h>
#include <unistd.h>

namespace WebView {

// Frames are not added to a connection that holds this many bytes yet to be written, and messages that say only how
// something is now are held back. With at most one frame record beyond it, the connection holds well below what makes
// the transport give up on a client.
static constexpr size_t frame_bytes_budget = 64 * MiB;
// The downloads a welcome lists are not bounded in number, and a data: URL holds all of its download.
static constexpr size_t maximum_download_url_bytes = 4 * KiB;
// A browsing_history record stays well below the largest one, also when every character of its text is escaped.
static constexpr u32 maximum_browsing_history_entries = 2000;
static constexpr size_t maximum_history_url_bytes = 4 * KiB;
static constexpr size_t maximum_history_title_bytes = 1 * KiB;

static ZweipunktServer* s_the_server;

static JsonValue echoed(JsonObject const& object, StringView key)
{
    if (auto value = object.get(key); value.has_value())
        return *value;
    return JsonValue {};
}

// The History database of the profile, opened as the Ladybird app opens it. A database that cannot be opened or is from
// a newer Ladybird is left as it is, and the history kept in memory instead.
static NonnullOwnPtr<HistoryStore> create_history_store(BrowserOptions const& options)
{
    if (options.disable_sql_database == DisableSQLDatabase::Yes)
        return HistoryStore::create_disabled();

    auto store = [&]() -> ErrorOr<OwnPtr<HistoryStore>> {
        // NB: The history store reads the table of the favicon store, which shares its database.
        auto database = TRY(Database::Database::create(Application::the().profile().paths().data, "History"sv));
        auto favicons_outcome = TRY(FaviconStore::migrate_schema(database, Database::MigrationMode::CheckOnly));
        auto history_outcome = TRY(HistoryStore::migrate_schema(database, Database::MigrationMode::CheckOnly));
        if (favicons_outcome != Database::MigrationOutcome::Success || history_outcome != Database::MigrationOutcome::Success)
            return nullptr;
        if (TRY(FaviconStore::migrate_schema(database)) != Database::MigrationOutcome::Success)
            return nullptr;
        if (TRY(HistoryStore::migrate_schema(database)) != Database::MigrationOutcome::Success)
            return nullptr;
        return TRY(HistoryStore::create(database));
    }();
    if (store.is_error())
        dbgln("zweipunkt: unable to open the History database: {}", store.error());
    else if (store.value())
        return store.release_value().release_nonnull();
    else
        dbgln("zweipunkt: the History database is from a newer Ladybird; the history is kept in memory");
    return HistoryStore::create();
}

ErrorOr<NonnullOwnPtr<ZweipunktServer>> ZweipunktServer::create(Core::AnonymousBuffer theme, BrowserOptions const& options)
{
    auto kind = options.zweipunkt_socket_path.has_value() || options.zweipunkt_socket_activation ? ZweipunktTransport::Kind::Socket : ZweipunktTransport::Kind::Stdio;
    auto transport = TRY(ZweipunktTransport::create(kind));
    auto maximum_views = options.zweipunkt_maximum_views.value_or(default_maximum_views);
    VERIFY(maximum_views >= 1 && maximum_views <= maximum_maximum_views);
    auto server = adopt_own(*new ZweipunktServer(move(theme), move(transport), maximum_views, create_history_store(options)));

    // NB: Without a URL on the command line, the options hold the new tab page.
    if (!options.raw_urls.is_empty() && !options.urls.is_empty()) {
        auto width = clamp(options.window_width, 1, ZweipunktProtocol::maximum_viewport_dimension);
        auto height = min(clamp(options.window_height, 1, ZweipunktProtocol::maximum_viewport_dimension), static_cast<int>(ZweipunktProtocol::maximum_viewport_area / width));
        auto device_pixel_ratio = clamp(options.device_pixel_ratio, ZweipunktProtocol::minimum_device_pixel_ratio, ZweipunktProtocol::maximum_device_pixel_ratio);
        auto& view = server->create_view({ width, height }, device_pixel_ratio);
        view.load_from_browser_ui(options.urls.first());
    }
    return server;
}

// The requests of the messages of control connections are replaced with objects that also name the connection, for the
// time the server handles them.
static constexpr auto control_connection_key = "control_connection"sv;

Optional<u64> ZweipunktServer::control_connection_of(JsonValue const& request)
{
    if (!request.is_object())
        return {};
    return request.as_object().get_u64(control_connection_key);
}

static bool signal_is_ignored(int signal_number)
{
    struct sigaction action {};
    return ::sigaction(signal_number, nullptr, &action) == 0 && action.sa_handler == SIG_IGN;
}

ZweipunktServer::ZweipunktServer(Core::AnonymousBuffer theme, NonnullOwnPtr<ZweipunktTransport> transport, size_t maximum_views, NonnullOwnPtr<HistoryStore> history_store)
    : m_theme(move(theme))
    , m_transport(move(transport))
    , m_history_store(move(history_store))
    , m_maximum_views(maximum_views)
    , m_frame_turns(frame_bytes_budget)
{
    s_the_server = this;

    m_frame_turns.on_turn = [this](u32 view_id) {
        if (auto* view = view_with_id(view_id))
            view->did_get_turn_to_send();
        else
            m_frame_turns.stop_sending(view_id);
    };

    m_transport->on_validate_hello = [](JsonObject const& hello) -> Optional<String> {
        if (hello.get_u32("protocol"sv) != ZweipunktProtocol::protocol_version)
            return "unsupported protocol version"_string;
        return {};
    };

    m_transport->on_client_connected = [this] {
        client_went_away();
    };

    m_transport->on_control = [this](JsonObject const& message) {
        handle_control(message);
    };

    m_transport->on_client_disconnected = [this] {
        dbgln("zweipunkt: client disconnected");
        client_went_away();
        // Nothing can connect to the standard streams again.
        if (m_transport->kind() == ZweipunktTransport::Kind::Stdio)
            shut_down();
    };

    m_transport->on_wrote = [this] {
        connection_wrote();
    };

    m_transport->on_control_connection_message = [this](u64 connection, JsonObject const& message) {
        handle_control_connection_message(connection, message);
    };

    m_transport->on_control_connection_closed = [this](u64 connection) {
        m_control_clients.remove(connection);
        for (auto& view : m_views)
            view->control_connection_closed(connection);
    };

    for (auto signal_number : { SIGINT, SIGTERM, SIGHUP }) {
        // A server started under nohup outlives its terminal.
        if (signal_number == SIGHUP && signal_is_ignored(SIGHUP))
            continue;
        m_signal_handler_ids.append(Core::EventLoop::register_signal(signal_number, [this](int) {
            shut_down();
        }));
    }
}

ZweipunktServer::~ZweipunktServer()
{
    for (auto id : m_signal_handler_ids)
        Core::EventLoop::unregister_signal(id);
    m_views.clear();
    m_closing_views.clear();
    m_transport->shutdown();
    s_the_server = nullptr;
}

// NB: A download that is not a view's own, such as one of a window that is not shown, is the only view's if there is
//     one view.
ZweipunktWebView* ZweipunktServer::view_of(ViewImplementation const* requesting_view)
{
    for (auto& view : m_views) {
        if (view.ptr() == requesting_view)
            return view.ptr();
    }
    if (m_views.size() == 1)
        return m_views.first().ptr();
    return nullptr;
}

Optional<ByteString> ZweipunktServer::download_directory(StringView name, ViewImplementation const* requesting_view)
{
    if (!s_the_server)
        return {};
    auto& server = *s_the_server;

    // A window that is not shown downloads nothing.
    if (requesting_view) {
        for (auto& opener : server.m_views) {
            if (opener->has_hidden_window(*requesting_view)) {
                server.send_error(opener->id(), ByteString::formatted("download blocked: {}", name));
                return {};
            }
        }
    }

    auto* view = server.view_of(requesting_view);

    auto directory = server.m_download_directory.value_or_lazy_evaluated([] { return Core::StandardPaths::downloads_directory(); });
    if (directory == "~"sv || directory.starts_with("~/"sv))
        directory = ByteString::formatted("{}{}", Core::StandardPaths::home_directory(), directory.substring_view(1));
    if (!directory.starts_with('/') || !FileSystem::is_directory(directory)) {
        dbgln("zweipunkt: no directory {} for the download of '{}'", directory, name);
        auto text = ByteString::formatted("download failed: {}: no directory {}", name, directory);
        server.send_error(view ? Optional<u32> { view->id() } : Optional<u32> {}, text);
        if (view)
            view->did_start_download();
        return {};
    }

    server.m_view_of_next_download = view ? Optional<u32> { view->id() } : Optional<u32> {};
    return directory;
}

static StringView download_status_name(FileDownloader::DownloadStatus status)
{
    switch (status) {
    case FileDownloader::DownloadStatus::InProgress:
        return "in_progress"sv;
    case FileDownloader::DownloadStatus::Paused:
        return "paused"sv;
    case FileDownloader::DownloadStatus::Completed:
        return "completed"sv;
    case FileDownloader::DownloadStatus::Canceled:
        return "canceled"sv;
    case FileDownloader::DownloadStatus::Failed:
        return "failed"sv;
    }
    VERIFY_NOT_REACHED();
}

JsonObject ZweipunktServer::download_description(FileDownloader::Download const& download) const
{
    JsonObject description;
    description.set("id"sv, download.id);
    if (auto view_id = m_download_origins.get(download.id).map([](auto const& origin) { return origin.view; }); view_id.has_value())
        description.set("view"sv, *view_id);
    else
        description.set("view"sv, JsonValue {});
    description.set("url"sv, ZweipunktProtocol::wire_text(download.url.serialize(), maximum_download_url_bytes));
    description.set("name"sv, ZweipunktProtocol::wire_text(download.destination.basename()));
    description.set("path"sv, ZweipunktProtocol::wire_text(download.destination.string()));
    description.set("status"sv, download_status_name(download.status));
    description.set("received"sv, download.downloaded_size);
    if (download.total_size.has_value())
        description.set("total"sv, *download.total_size);
    else
        description.set("total"sv, JsonValue {});
    description.set("resumable"sv, download.can_resume);
    if (download.status == FileDownloader::DownloadStatus::Failed && download.error.has_value())
        description.set("error"sv, ZweipunktProtocol::wire_text(*download.error));
    else
        description.set("error"sv, JsonValue {});
    return description;
}

void ZweipunktServer::download_added(FileDownloader::Download const& download)
{
    auto view_id = m_view_of_next_download;
    m_view_of_next_download = {};
    auto* view = view_with_id(view_id);
    if (view) {
        // NB: A window that closes for the download leaves it to the page that opened the window.
        auto* named_for = view->closes_for_download() ? view_with_id(view->opener()) : view;
        m_download_origins.set(download.id, { view->id(), named_for ? named_for->id() : view->id(), view->owner(), false });
        if (named_for)
            named_for->did_begin_download(download.id);
    }

    auto message = download_description(download);
    message.set("type"sv, "download"sv);
    send(message);

    if (view)
        view->did_start_download();
}

Optional<String> ZweipunktServer::download_under_way(ReadonlySpan<u64> downloads) const
{
    for (auto id : downloads) {
        auto download = Application::the().file_downloader().download(id);
        if (download.has_value() && download->status == FileDownloader::DownloadStatus::InProgress)
            return ZweipunktProtocol::wire_text(download->destination.basename());
    }
    return {};
}

void ZweipunktServer::add_downloads_to(JsonObject& answer, u32 view) const
{
    JsonArray downloads;
    for (auto const& download : Application::the().file_downloader().downloads()) {
        auto origin = m_download_origins.get(download.id);
        if (origin.has_value() && origin->named_for == view && (FileDownloader::status_is_active(download.status) || !origin->was_named_as_over))
            downloads.must_append(download_description(download));
    }
    if (!downloads.is_empty())
        answer.set("downloads"sv, move(downloads));
}

void ZweipunktServer::did_name_downloads_of(u32 view)
{
    for (auto& [id, origin] : m_download_origins) {
        if (origin.named_for != view || origin.was_named_as_over)
            continue;
        auto download = Application::the().file_downloader().download(id);
        origin.was_named_as_over = !download.has_value() || !FileDownloader::status_is_active(download->status);
    }
}

void ZweipunktServer::handle_request_downloads(JsonObject const& message)
{
    auto request = echoed(message, "request"sv);
    auto connection = control_connection_of(request);
    auto client = connection.has_value() ? m_control_clients.get(*connection) : Optional<ControlClient const&> {};
    JsonArray downloads;
    for (auto const& download : Application::the().file_downloader().downloads()) {
        // NB: The view of a download may be closed, so its owner is the one of then.
        if (client.has_value() && client->has_own_views_only) {
            auto origin = m_download_origins.get(download.id);
            if (!origin.has_value() || !origin->owner.has_value() || *origin->owner != client->name)
                continue;
        }
        downloads.must_append(download_description(download));
    }
    JsonObject answer;
    answer.set("type"sv, "downloads"sv);
    answer.set("request"sv, move(request));
    answer.set("downloads"sv, move(downloads));
    send(answer);
}

void ZweipunktServer::download_updated(FileDownloader::Download const& download)
{
    auto message = download_description(download);
    message.set("type"sv, "download"sv);
    send(message);
}

void ZweipunktServer::download_removed(u64 id, IsPrivate)
{
    m_download_origins.remove(id);
    JsonObject message;
    message.set("type"sv, "download_removed"sv);
    message.set("id"sv, id);
    send(message);
}

void ZweipunktServer::handle_download_command(StringView type, JsonObject const& message)
{
    auto& file_downloader = Application::the().file_downloader();
    if (type == "clear_downloads"sv) {
        (void)file_downloader.prune_inactive_downloads(IsPrivate::No);
        return;
    }

    auto id = message.get_u64("id"sv);
    if (!id.has_value()) {
        send_error({}, ByteString::formatted("{} needs an id", type));
        return;
    }
    auto download = file_downloader.download(*id);
    if (!download.has_value()) {
        send_error({}, ByteString::formatted("no download {}", *id));
        return;
    }

    // NB: The download that changes is sent to the client as it changes.
    if (type == "pause_download"sv) {
        if (download->status != FileDownloader::DownloadStatus::InProgress || !download->can_resume)
            send_error({}, ByteString::formatted("download {} cannot be paused", *id));
        else
            file_downloader.pause_download(*id);
    } else if (type == "resume_download"sv) {
        if (download->status != FileDownloader::DownloadStatus::Paused) {
            send_error({}, ByteString::formatted("download {} is not paused", *id));
        } else {
            file_downloader.resume_download(*id);
            // NB: A resume that starts again from the first byte says nothing until the response arrives.
            if (auto resumed = file_downloader.download(*id); resumed.has_value()) {
                auto description = download_description(*resumed);
                description.set("type"sv, "download"sv);
                send(description);
            }
        }
    } else {
        if (!FileDownloader::status_is_active(download->status))
            send_error({}, ByteString::formatted("download {} is over", *id));
        else
            file_downloader.cancel_download(*id);
    }
}

void ZweipunktServer::remove_history_since(UnixDateTime since)
{
    if (s_the_server)
        s_the_server->m_history_store->remove_entries_accessed_since(since);
}

void ZweipunktServer::handle_request_browsing_history(JsonObject const& message)
{
    auto request = echoed(message, "request"sv);
    if (request.is_null()) {
        send_error({}, "request_browsing_history needs a request"sv);
        return;
    }
    auto limit = message.get_u32("limit"sv);
    if (!limit.has_value() || *limit < 1 || *limit > maximum_browsing_history_entries) {
        send_error({}, ByteString::formatted("request_browsing_history needs a limit from 1 to {}", maximum_browsing_history_entries), request);
        return;
    }

    JsonArray entries;
    for (auto const& entry : m_history_store->list_entries({}, 0, *limit)) {
        // NB: A URL that is cut cannot be loaded.
        if (entry.url.bytes().size() > maximum_history_url_bytes)
            continue;
        JsonObject object;
        object.set("url"sv, entry.url);
        if (entry.title.has_value())
            object.set("title"sv, ZweipunktProtocol::wire_text(*entry.title, maximum_history_title_bytes));
        else
            object.set("title"sv, JsonValue {});
        entries.must_append(move(object));
    }

    JsonObject answer;
    answer.set("type"sv, "browsing_history"sv);
    answer.set("request"sv, move(request));
    answer.set("entries"sv, move(entries));
    send(answer);
}

void ZweipunktServer::client_went_away()
{
    m_client = {};
    m_frame_turns.reset();
    for (auto& view : m_views)
        view->client_went_away();
}

void ZweipunktServer::shut_down()
{
    // The socket and the shared memory go now, in case the rest of the process does not get to exit in order.
    m_transport->shutdown();
    client_went_away();
    Core::EventLoop::current().quit(0);
}

bool ZweipunktServer::send(JsonObject const& message)
{
    auto request = message.get("request"sv);
    if (auto connection = request.has_value() ? control_connection_of(*request) : Optional<u64> {}; connection.has_value()) {
        auto const* view = view_with_id(message.get_u32("view"sv));
        if (view && !reaches(*request, *view))
            view = nullptr;
        auto encoded = [&](bool with_state) {
            auto answer = message;
            answer.remove("request"sv);
            if (auto own_request = request->as_object().get("request"sv); own_request.has_value())
                answer.set("request"sv, *own_request);
            if (view && with_state) {
                view->add_state_to(answer);
                add_downloads_to(answer, view->id());
            }
            return ZweipunktProtocol::encode_control_record(answer);
        };
        auto has_state = true;
        auto record = encoded(has_state);
        // NB: The state of the view can be what makes an answer too long for a record.
        if (record.is_error()) {
            has_state = false;
            record = encoded(has_state);
        }
        if (record.is_error()) {
            dbgln("zweipunkt: dropping a '{}' message to a control connection that does not fit a record", message.get_string("type"sv).value_or({}));
            return false;
        }
        m_transport->send_record_to_control_connection(*connection, record.release_value());
        if (view && has_state)
            did_name_downloads_of(view->id());
        return true;
    }

    auto record = ZweipunktProtocol::encode_control_record(message);
    if (record.is_error()) {
        dbgln("zweipunkt: dropping a '{}' message that does not fit a record", message.get_string("type"sv).value_or({}));
        return false;
    }
    send_record(record.release_value());
    return true;
}

void ZweipunktServer::send_record(ByteBuffer&& record)
{
    if (has_ready_client())
        m_transport->send_record(move(record));
}

void ZweipunktServer::send_error(Optional<u32> view, StringView text, JsonValue request)
{
    JsonObject error;
    error.set("type"sv, "error"sv);
    if (view.has_value())
        error.set("view"sv, *view);
    error.set("message"sv, ZweipunktProtocol::wire_text(text));
    if (!request.is_null())
        error.set("request"sv, move(request));
    send(error);
}

bool ZweipunktServer::begin_frame_turn(ZweipunktWebView& view)
{
    return m_frame_turns.begin_turn(view.id(), m_transport->queued_bytes());
}

void ZweipunktServer::end_frame_turn(ZweipunktWebView& view, bool between_bands)
{
    m_frame_turns.end_turn(view.id(), between_bands);
}

void ZweipunktServer::stop_waiting_for_frame_turn(ZweipunktWebView& view)
{
    m_frame_turns.stop_waiting(view.id());
}

void ZweipunktServer::stop_sending_frames(ZweipunktWebView& view)
{
    m_frame_turns.stop_sending(view.id());
}

bool ZweipunktServer::connection_is_behind() const
{
    return m_transport->queued_bytes() >= frame_bytes_budget;
}

void ZweipunktServer::connection_wrote()
{
    for (auto& view : m_views)
        view->connection_wrote();
    m_frame_turns.connection_wrote(m_transport->queued_bytes());
}

i64 ZweipunktServer::viewport_area_left_for(ZweipunktWebView const* view) const
{
    auto area = ZweipunktProtocol::maximum_total_viewport_area;
    for (auto const& other : m_views) {
        if (other.ptr() != view)
            area -= other->viewport_area();
    }
    return area;
}

bool ZweipunktServer::reaches(JsonValue const& request, ZweipunktWebView const& view) const
{
    auto connection = control_connection_of(request);
    auto client = connection.has_value() ? m_control_clients.get(*connection) : Optional<ControlClient const&> {};
    if (!client.has_value() || !client->has_own_views_only)
        return true;
    return view.owner().has_value() && *view.owner() == client->name;
}

ZweipunktWebView* ZweipunktServer::view_with_id(Optional<u32> view_id)
{
    if (!view_id.has_value())
        return nullptr;
    for (auto& view : m_views) {
        if (view->id() == *view_id)
            return view.ptr();
    }
    return nullptr;
}

void ZweipunktServer::view_did_close(Badge<ZweipunktWebView>, u32 view_id)
{
    // NB: The view is gone for the client at once, as it was told so. It is destroyed later, as this is called from it.
    auto index = m_views.find_first_index_if([&](auto const& view) { return view->id() == view_id; });
    if (!index.has_value())
        return;
    m_closing_views.append(m_views.take(*index));
    m_frame_turns.stop_sending(view_id);
    Core::deferred_invoke([this, view_id] {
        m_closing_views.remove_first_matching([&](auto const& view) { return view->id() == view_id; });
    });
}

ZweipunktWebView& ZweipunktServer::create_view(Web::DevicePixelSize size, double device_pixel_ratio, Optional<CanonicalTraversable&> traversable)
{
    VERIFY(m_views.size() < m_maximum_views);
    m_views.append(ZweipunktWebView::create(m_theme, size, device_pixel_ratio, *this, m_next_view_id++, traversable));
    return *m_views.last();
}

ZweipunktWebView* ZweipunktServer::open_view(Badge<ZweipunktWebView>, ZweipunktWebView& opener, Optional<CanonicalTraversable&> traversable)
{
    // The window of a view that no client is shown is hidden as that view is, and no client has to take it.
    auto is_hidden = !opener.is_visible_to_client();
    Optional<String> refusal;
    if (!is_hidden && !m_client.takes_popups)
        refusal = "the client takes no windows that pages open"_string;
    else if (m_views.size() >= m_maximum_views)
        refusal = MUST(String::formatted("the server has {} views, which is as many as it can have", m_maximum_views));
    else if (viewport_area_left_for(nullptr) < opener.viewport_area())
        refusal = "the viewports of the views leave no room for a window of this size"_string;
    if (refusal.has_value()) {
        opener.did_refuse_window(refusal.release_value());
        return nullptr;
    }

    auto& view = create_view(opener.viewport_size(), opener.device_pixel_ratio(), traversable);
    view.did_get_opened_by(opener.id());
    view.set_owner(opener.owner());
    opener.did_open_view(view.id());
    if (is_hidden)
        view.hide_from_client();
    auto created = view.description();
    created.set("type"sv, is_hidden ? "view_added"sv : "view_created"sv);
    created.set("opener"sv, opener.id());
    send(created);
    if (traversable.has_value()) {
        if (has_ready_client())
            view.client_changed();
        return &view;
    }
    // NB: The caller loads a URL in a view for a tab once this returns, which the first state then tells.
    Core::deferred_invoke([this, weak_view = view.make_weak_ptr<ZweipunktWebView>()] {
        if (weak_view && has_ready_client())
            weak_view->client_changed();
    });
    return &view;
}

void ZweipunktServer::remove_view(u32 view_id)
{
    m_views.remove_first_matching([&](auto const& view) { return view->id() == view_id; });
    m_frame_turns.stop_sending(view_id);
}

void ZweipunktServer::handle_control(JsonObject const& message)
{
    auto type = message.get_string("type"sv);
    if (!type.has_value())
        return;

    // NB: The transport makes a connection the client only for a hello, which is then the first message.
    if (!m_client.hello_done) {
        if (*type == "hello"sv)
            handle_hello(message);
        return;
    }

    // NB: Only a message of a control connection names one there.
    if (auto request = message.get("request"sv); request.has_value() && control_connection_of(*request).has_value()) {
        send_error({}, "a request is an integer"sv);
        return;
    }
    if (*type == "ping"sv) {
        JsonObject pong;
        pong.set("type"sv, "pong"sv);
        pong.set("id"sv, echoed(message, "id"sv));
        send(pong);
        return;
    }
    if (*type == "hello"sv) {
        send_error({}, "hello was already sent"sv);
        return;
    }
    if (*type == "create_view"sv) {
        handle_create_view(message);
        return;
    }
    if (*type == "close_view"sv) {
        handle_close_view(message);
        return;
    }
    if (type->is_one_of("pause_download"sv, "resume_download"sv, "cancel_download"sv, "clear_downloads"sv)) {
        handle_download_command(*type, message);
        return;
    }
    if (*type == "request_browsing_history"sv) {
        handle_request_browsing_history(message);
        return;
    }
    if (*type == "request_views"sv) {
        handle_request_views(message);
        return;
    }

    auto view_id = message.get_u32("view"sv);

    // A client that cannot map the segment of one view cannot map those of the others either.
    if (*type == "shm_failed"sv) {
        m_client.uses_shared_memory = false;
        for (auto& view : m_views) {
            if (view->id() == view_id)
                view->client_cannot_use_shared_memory();
            else
                view->client_stopped_using_shared_memory();
        }
        return;
    }

    if (auto* view = view_with_id(view_id)) {
        view->handle_message(*type, message);
        return;
    }

    // An answer or acknowledgement for a view that is gone needs no reply, and unknown messages are ignored.
    static constexpr Array commands = {
        "mouse"sv, "key"sv, "text"sv, "set_viewport"sv, "set_visibility"sv, "set_focus"sv, "load"sv, "load_html"sv,
        "reload"sv, "stop"sv, "history"sv, "zoom"sv, "find"sv, "find_step"sv, "edit"sv, "paste"sv,
        "request_selection"sv, "screenshot"sv, "eval"sv, "complete"sv, "click"sv, "fill"sv, "wait_for"sv,
        "wait_for_load"sv, "set_console"sv, "request_console"sv, "request_source"sv, "hints"sv, "hints_narrow"sv,
        "hints_end"sv, "request_snapshot"sv, "press"sv, "hover"sv, "request_network"sv
    };
    if (type->starts_with_bytes("hints"sv) && commands.contains_slow(type->bytes_as_string_view())) {
        // NB: An error that answers a hints message names the session it did.
        JsonObject error;
        error.set("type"sv, "error"sv);
        if (view_id.has_value())
            error.set("view"sv, *view_id);
        error.set("message"sv, "unknown view"sv);
        if (auto id = message.get("id"sv); id.has_value())
            error.set("id"sv, *id);
        send(error);
    } else if (commands.contains_slow(type->bytes_as_string_view())) {
        send_error(view_id, "unknown view"sv, echoed(message, "request"sv));
    }
}

void ZweipunktServer::handle_control_connection_message(u64 connection, JsonObject const& message)
{
    auto type = message.get_string("type"sv).value_or({});
    JsonObject request;
    request.set(control_connection_key, connection);
    if (type == "control_hello"sv) {
        auto name = message.get_string("client"sv).value_or({});
        dbgln("zweipunkt: control connection of '{}'", name);
        // NB: A connection is what its first control_hello said.
        m_control_clients.set(connection, { move(name), message.get_string("views"sv).value_or({}) == "own"sv }, AK::HashSetExistingEntryBehavior::Keep);
        auto answer = welcome();
        answer.set("request"sv, move(request));
        send(answer);
        return;
    }
    auto own_request = echoed(message, "request"sv);
    if (own_request.is_null()) {
        send_error({}, "a message of a control connection needs a request"sv, move(request));
        return;
    }
    request.set("request"sv, move(own_request));
    auto command = message;
    command.set("request"sv, request);

    if (type == "request_views"sv) {
        handle_request_views(command);
        return;
    }
    if (type == "request_downloads"sv) {
        handle_request_downloads(command);
        return;
    }
    if (type == "request_browsing_history"sv) {
        if (auto client = m_control_clients.get(connection); client.has_value() && client->has_own_views_only)
            send_error({}, "the browsing history is not for a connection that has its own views only"sv, move(request));
        else
            handle_request_browsing_history(command);
        return;
    }
    if (type == "create_view"sv) {
        handle_create_view(command);
        return;
    }
    if (type == "close_view"sv) {
        handle_close_view(command);
        return;
    }
    if (type == "shut_down"sv) {
        if (auto client = m_control_clients.get(connection); client.has_value() && client->has_own_views_only) {
            send_error({}, "shut_down is not for a connection that has its own views only"sv, move(request));
            return;
        }
        dbgln("zweipunkt: a control connection shuts the server down");
        JsonObject done;
        done.set("type"sv, "done"sv);
        done.set("request"sv, move(request));
        send(done);
        // NB: This runs in a callback of a connection, and shut_down() closes them all.
        Core::deferred_invoke([this] {
            shut_down();
        });
        return;
    }

    if (!type.is_one_of("click"sv, "color_picker_closed"sv, "date_picker_closed"sv, "dialog_closed"sv, "eval"sv,
            "external_url_closed"sv, "file_picker_closed"sv, "fill"sv, "history"sv, "hover"sv, "load"sv, "load_html"sv,
            "permission_closed"sv, "press"sv, "reload"sv, "request_console"sv, "request_network"sv,
            "request_selection"sv, "request_snapshot"sv, "request_source"sv, "screenshot"sv, "select_closed"sv,
            "set_viewport"sv, "stop"sv, "wait_for"sv, "wait_for_load"sv)) {
        send_error({}, ByteString::formatted("not a message for a control connection: {}", type), move(request));
        return;
    }
    auto view_id = message.get_u32("view"sv);
    auto* view = view_with_id(view_id);
    if (!view || !reaches(request, *view)) {
        send_error(view_id, "unknown view"sv, move(request));
        return;
    }
    view->handle_message(type, command);
}

void ZweipunktServer::handle_request_views(JsonObject const& message)
{
    auto request = echoed(message, "request"sv);
    if (request.is_null()) {
        send_error({}, "request_views needs a request"sv);
        return;
    }
    JsonArray views;
    for (auto const& view : m_views) {
        if (!reaches(request, *view))
            continue;
        auto description = view->description();
        description.set("visible"sv, view->is_visible_to_client());
        if (auto const& owner = view->owner(); owner.has_value())
            description.set("owner"sv, *owner);
        else
            description.set("owner"sv, JsonValue {});
        if (auto opener = view->opener(); opener.has_value())
            description.set("opener"sv, *opener);
        else
            description.set("opener"sv, JsonValue {});
        view->add_state_to(description);
        add_downloads_to(description, view->id());
        views.must_append(move(description));
    }
    JsonObject answer;
    answer.set("type"sv, "views"sv);
    answer.set("request"sv, move(request));
    answer.set("views"sv, move(views));
    send(answer);
}

void ZweipunktServer::handle_hello(JsonObject const& message)
{
    // The client lists what it decodes in the order it prefers.
    m_client.accepts_zstd = false;
    if (auto encodings = message.get_array("encodings"sv); encodings.has_value()) {
        for (auto const& encoding : encodings->values()) {
            if (!encoding.is_string())
                continue;
            if (encoding.as_string() == "zstd"sv)
                m_client.accepts_zstd = true;
            if (encoding.as_string() == "zstd"sv || encoding.as_string() == "raw"sv)
                break;
        }
    }
    // NB: Only the client knows whether it runs on this machine.
    m_client.uses_shared_memory = message.get_bool("shm"sv).value_or(false);
    m_client.takes_popups = message.get_bool("popups"sv).value_or(false);
    m_client.hello_done = true;
    m_download_directory = {};
    if (auto directory = message.get_string("download_directory"sv); directory.has_value())
        m_download_directory = directory->to_byte_string();

    dbgln("zweipunkt: client '{}' connected over {}", message.get_string("client"sv).value_or({}), m_transport->kind() == ZweipunktTransport::Kind::Stdio ? "stdio"sv : "a socket"sv);

    auto answer = welcome();
    answer.set("encoding"sv, m_client.accepts_zstd ? "zstd"sv : "raw"sv);
    answer.set("shm"sv, m_client.uses_shared_memory);
    JsonArray views;
    for (auto const& view : m_views)
        views.must_append(view->description());
    answer.set("views"sv, move(views));
    JsonArray downloads;
    for (auto const& download : Application::the().file_downloader().downloads())
        downloads.must_append(download_description(download));
    answer.set("downloads"sv, move(downloads));
    send(answer);

    for (auto& view : m_views)
        view->client_changed();
}

JsonObject ZweipunktServer::welcome() const
{
    char hostname[256] {};
    (void)::gethostname(hostname, sizeof(hostname) - 1);
#if defined(AK_OS_MACOS)
    auto platform = "macos"sv;
#elif defined(AK_OS_LINUX)
    auto platform = "linux"sv;
#else
    auto platform = "unknown"sv;
#endif

    JsonObject host;
    host.set("hostname"sv, ZweipunktProtocol::wire_text(StringView { hostname, strlen(hostname) }));
    host.set("platform"sv, platform);

    JsonObject welcome;
    welcome.set("type"sv, "welcome"sv);
    welcome.set("protocol"sv, ZweipunktProtocol::protocol_version);
    welcome.set("server"sv, zweipunkt_version_string());
    welcome.set("log"sv, ZweipunktProtocol::wire_text(ZweipunktTransport::log_path()));
    welcome.set("host"sv, move(host));
    JsonArray features;
    features.must_append("hints"sv);
    features.must_append("eval"sv);
    features.must_append("elements"sv);
    features.must_append("downloads"sv);
    features.must_append("history"sv);
    features.must_append("source"sv);
    if (m_transport->kind() == ZweipunktTransport::Kind::Socket)
        features.must_append("control"sv);
    features.must_append("click_load"sv);
    features.must_append("load_result"sv);
    features.must_append("answer_state"sv);
    features.must_append("console_messages"sv);
    features.must_append("console_load_errors"sv);
    features.must_append("snapshot"sv);
    features.must_append("control_popups"sv);
    features.must_append("control_input"sv);
    features.must_append("control_own_views"sv);
    features.must_append("shut_down"sv);
    features.must_append("control_pickers"sv);
    features.must_append("control_downloads"sv);
    features.must_append("elements_in_frames"sv);
    features.must_append("network_requests"sv);
    features.must_append("fill_keys"sv);
    features.must_append("covered_by"sv);
    welcome.set("features"sv, move(features));
    welcome.set("max_views"sv, static_cast<u64>(m_maximum_views));
    return welcome;
}

void ZweipunktServer::handle_create_view(JsonObject const& message)
{
    auto request = echoed(message, "request"sv);
    if (m_views.size() >= m_maximum_views) {
        StringBuilder text;
        text.appendff("the server has {} views, which is as many as it can have", m_maximum_views);
        send_error({}, text.string_view(), request);
        return;
    }

    auto viewport = ZweipunktProtocol::viewport_from(message, { { 800, 600 }, 1.0 }, viewport_area_left_for(nullptr));
    if (viewport.is_error()) {
        send_error({}, viewport.error().string_literal(), request);
        return;
    }

    Optional<URL::URL> url;
    if (auto text = message.get_string("url"sv); text.has_value() && !text->is_empty()) {
        url = sanitize_url(*text, Application::settings().search_engine_settings().engine);
        if (!url.has_value()) {
            StringBuilder error;
            error.appendff("not a URL: {}", *text);
            send_error({}, error.string_view(), request);
            return;
        }
    }

    auto& view = create_view(viewport.value().size, viewport.value().device_pixel_ratio);

    // The client did not ask for a view that a control connection makes: it hears of it, and shows it or does not.
    auto connection = control_connection_of(request);
    auto is_for_client = !connection.has_value();
    if (!is_for_client) {
        view.set_owner(m_control_clients.get(*connection).map([](auto const& client) { return client.name; }).value_or({}));
        view.hide_from_client();
        auto added = view.description();
        added.set("type"sv, "view_added"sv);
        send(added);
    }

    auto created = view.description();
    created.set("type"sv, "view_created"sv);
    if (!request.is_null())
        created.set("request"sv, request);

    // The load starts before the first state goes out, so that state says the view is loading, and before the answer:
    // the one to a control connection has the state of the view when it is sent.
    if (url.has_value())
        view.load_from_browser_ui(*url);
    send(created);
    if (is_for_client || has_ready_client())
        view.client_changed();
}

void ZweipunktServer::handle_close_view(JsonObject const& message)
{
    auto request = echoed(message, "request"sv);
    auto is_for_control_connection = control_connection_of(request).has_value();
    auto view_id = message.get_u32("view"sv);
    auto* view = view_with_id(view_id);
    if (view && !reaches(request, *view))
        view = nullptr;
    if (!view) {
        // NB: A view its page closed was announced closed to the client already.
        if (is_for_control_connection || !view_id.has_value() || *view_id >= m_next_view_id)
            send_error(view_id, "unknown view"sv, move(request));
        return;
    }

    view->will_close();
    remove_view(*view_id);

    JsonObject closed;
    closed.set("type"sv, "view_closed"sv);
    closed.set("view"sv, *view_id);
    closed.set("reason"sv, "client"sv);
    send(closed);

    if (is_for_control_connection) {
        JsonObject done;
        done.set("type"sv, "done"sv);
        done.set("view"sv, *view_id);
        done.set("request"sv, move(request));
        send(done);
    }
}

}
