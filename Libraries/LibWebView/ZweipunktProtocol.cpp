/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Endian.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/JsonArray.h>
#include <AK/Math.h>
#include <AK/QuickSort.h>
#include <AK/StringBuilder.h>
#include <AK/Utf8View.h>
#include <LibURL/Parser.h>
#include <LibWebView/ZweipunktProtocol.h>

namespace WebView::ZweipunktProtocol {

using Web::UIEvents::KeyCode;
using Web::UIEvents::KeyModifier;
using Web::UIEvents::MouseButton;

template<typename T>
static void append_little_endian(ByteBuffer& buffer, T value)
{
    LittleEndian<T> little_endian { value };
    buffer.append(&little_endian, sizeof(little_endian));
}

static void append_record_header_unchecked(ByteBuffer& buffer, RecordKind kind, size_t payload_length)
{
    append_little_endian<u32>(buffer, payload_length + 1);
    buffer.append(to_underlying(kind));
}

ErrorOr<void> append_record_header(ByteBuffer& buffer, RecordKind kind, size_t payload_length)
{
    if (payload_length + 1 > maximum_record_length)
        return Error::from_string_literal("The payload is too long for a record");
    append_record_header_unchecked(buffer, kind, payload_length);
    return {};
}

void begin_record(ByteBuffer& buffer, RecordKind kind)
{
    VERIFY(buffer.is_empty());
    append_record_header_unchecked(buffer, kind, 0);
}

ErrorOr<void> finish_record(ByteBuffer& buffer)
{
    VERIFY(buffer.size() >= record_header_size);
    auto length = buffer.size() - sizeof(u32);
    if (length > maximum_record_length)
        return Error::from_string_literal("The payload is too long for a record");
    LittleEndian<u32> little_endian { static_cast<u32>(length) };
    __builtin_memcpy(buffer.data(), &little_endian, sizeof(little_endian));
    return {};
}

void append_frame_header(ByteBuffer& buffer, FrameHeader const& header)
{
    auto size_before = buffer.size();
    append_little_endian<u32>(buffer, header.seq);
    append_little_endian<u32>(buffer, header.view);
    append_little_endian<u32>(buffer, header.width);
    append_little_endian<u32>(buffer, header.height);
    append_little_endian<u64>(buffer, bit_cast<u64>(header.dpr));
    append_little_endian<u32>(buffer, header.damage_x);
    append_little_endian<u32>(buffer, header.damage_y);
    append_little_endian<u32>(buffer, header.damage_width);
    append_little_endian<u32>(buffer, header.damage_height);
    buffer.append(to_underlying(header.encoding));
    buffer.append(header.flags);
    append_little_endian<u16>(buffer, 0);
    VERIFY(buffer.size() - size_before == frame_header_size);
}

String wire_text(StringView text, size_t maximum_bytes)
{
    if (text.length() > maximum_bytes) {
        auto length = maximum_bytes;
        while (length > 0 && (static_cast<u8>(text[length]) & 0xc0) == 0x80)
            --length;
        text = text.substring_view(0, length);
    }
    return String::from_utf8_with_replacement_character(text, String::WithBOMHandling::No);
}

ErrorOr<AK::Duration> timeout_from(JsonObject const& object)
{
    auto milliseconds = default_eval_timeout_in_milliseconds;
    if (auto timeout = object.get("timeout"sv); timeout.has_value() && !timeout->is_null()) {
        if (!timeout->is_number())
            return Error::from_string_literal("the timeout is a number of milliseconds");
        milliseconds = static_cast<i64>(clamp(timeout->get_double_with_precision_loss().value(), 1.0, static_cast<double>(maximum_eval_timeout_in_milliseconds)));
    }
    return AK::Duration::from_milliseconds(milliseconds);
}

ErrorOr<Eval> eval_from(JsonObject const& object)
{
    auto source = object.get_string("source"sv);
    if (!source.has_value())
        return Error::from_string_literal("eval needs a source");
    auto print = object.get("print"sv);
    if (print.has_value() && !print->is_null() && !print->is_bool())
        return Error::from_string_literal("print is true or false");

    Eval eval { source.release_value(), TRY(timeout_from(object)), print.has_value() && print->is_bool() && print->as_bool() };

    auto arguments = object.get("args"sv);
    if (!arguments.has_value() || arguments->is_null())
        return eval;
    if (!arguments->is_array())
        return Error::from_string_literal("the args of an eval are an array");

    // NB: The source may end in a comment, which the line break ends.
    StringBuilder call;
    call.appendff("({}\n)(", eval.source);
    for (size_t i = 0; i < arguments->as_array().size(); ++i) {
        if (i != 0)
            call.append(',');
        arguments->as_array().at(i).serialize(call);
    }
    call.append(')');
    eval.source = TRY(call.to_string());
    return eval;
}

Optional<u64> ref_from(StringView ref)
{
    if (ref.length() < 2 || ref[0] != 'e' || !all_of(ref.substring_view(1), is_ascii_digit))
        return {};
    return ref.substring_view(1).to_number<u64>(TrimWhitespace::No);
}

static Optional<Key> key_that_types(u32 code_point)
{
    auto code = Web::UIEvents::code_point_to_key_code(code_point);
    // NB: A control character that no key types is none.
    if (code == KeyCode::Key_Invalid && is_unicode_control(code_point))
        return {};
    return Key { code, code_point };
}

Optional<Key> key_from(StringView name)
{
    if (Utf8View characters { name }; characters.length() == 1)
        return key_that_types(*characters.begin());

    auto code = key_code_from_name(name);
    if (!code.has_value() || code == KeyCode::Key_Invalid)
        return {};
    switch (*code) {
    case KeyCode::Key_Return:
        return Key { *code, '\n' };
    case KeyCode::Key_Tab:
        return Key { *code, '\t' };
    case KeyCode::Key_Backspace:
        return Key { *code, '\b' };
    case KeyCode::Key_Escape:
        return Key { *code, 27 };
    case KeyCode::Key_Delete:
        return Key { *code, 127 };
    case KeyCode::Key_Space:
        return Key { *code, ' ' };
    default:
        return Key { *code, 0 };
    }
}

ErrorOr<ElementRequest> element_request_from(StringView type, JsonObject const& object)
{
    ElementRequest request;
    if (type.is_one_of("wait_for_load"sv, "dialog_closed"sv, "history"sv)) {
        request.timeout = TRY(timeout_from(object));
        return request;
    }

    auto is_snapshot = type == "request_snapshot"sv;
    auto needs_no_element = is_snapshot || type == "press"sv;
    if (auto selector = object.get_string("selector"sv); selector.has_value())
        request.selector = *selector;
    if (object.has("ref"sv)) {
        if (object.has("selector"sv))
            return Error::from_string_literal("a selector or a ref is needed, not both");
        if (auto ref = object.get_string("ref"sv); ref.has_value())
            request.ref = ref_from(*ref);
        if (!request.ref.has_value())
            return Error::from_string_literal("a ref is e and a number, as a snapshot gives it");
    } else if (!request.selector.has_value() && needs_no_element && object.has("selector"sv)) {
        return Error::from_string_literal("the selector is not a string");
    } else if (!request.selector.has_value() && !needs_no_element) {
        return Error::from_string_literal("a selector or a ref is needed");
    }

    if (type == "fill"sv) {
        auto text = object.get_string("text"sv);
        if (!text.has_value())
            return Error::from_string_literal("fill needs a text");
        request.text = text.release_value();
        if (object.has("keys"sv)) {
            auto types = object.get_bool("keys"sv);
            if (!types.has_value())
                return Error::from_string_literal("the keys of a fill is true or false");
            if (*types) {
                // NB: The text that the field holds is selected when the keys come, so Backspace leaves none.
                if (request.text.is_empty())
                    request.keys.append(key_from("Backspace"sv).release_value());
                for (auto code_point : request.text.code_points()) {
                    // NB: A tab would move the focus, and what follows it would go to another field.
                    //     AK's is_unicode_control() takes the tilde for a control character.
                    auto is_control = is_ascii_c0_control(code_point) || (code_point >= 0x7f && code_point <= 0x9f);
                    if (code_point != '\n' && is_control)
                        return Error::from_string_literal("the text of a fill with keys has a control character that is no line break");
                    request.keys.append(key_that_types(code_point).release_value());
                }
            }
        }
    }
    if (type == "press"sv) {
        auto name = object.get_string("key"sv);
        if (!name.has_value() || name->is_empty())
            return Error::from_string_literal("press needs a key");
        auto key = key_from(*name);
        if (!key.has_value())
            return Error::from_string_literal("the key of a press is the name of a key, such as Return, or one character");
        request.key = *key;
        request.modifiers = modifiers_from_protocol(object.get_u32("modifiers"sv).value_or(0));
    }
    if (is_snapshot) {
        auto offset = object.get_u64("offset"sv);
        auto limit = object.get_u64("limit"sv);
        if ((object.has("offset"sv) && !offset.has_value()) || (object.has("limit"sv) && limit.value_or(0) < 1))
            return Error::from_string_literal("request_snapshot needs whole numbers for offset and limit, and a limit of at least 1");
        request.offset = offset.value_or(0);
        request.limit = min(limit.value_or(default_snapshot_bytes), maximum_snapshot_bytes);
    }
    request.timeout = TRY(timeout_from(object));
    return request;
}

ErrorOr<JsonValue> eval_value_from_json(StringView json)
{
    if (json.length() > maximum_eval_value_bytes)
        return Error::from_string_literal("the value is too long");
    if (!Utf8View { json }.validate(AllowLonelySurrogates::No))
        return Error::from_string_literal("the value is not UTF-8");

    auto code_unit_at = [&](size_t index) -> Optional<u16> {
        if (index + 6 > json.length() || json[index] != '\\' || json[index + 1] != 'u')
            return {};
        return parse_hexadecimal_number<u16>(json.substring_view(index + 2, 4), TrimWhitespace::No);
    };

    // JSON.stringify() escapes just the surrogates that are not part of a pair, but what a process sends can be
    // anything.
    StringBuilder builder { json.length() };
    for (size_t i = 0; i < json.length();) {
        if (json[i] != '\\') {
            builder.append(json[i++]);
            continue;
        }
        auto code_unit = code_unit_at(i);
        if (!code_unit.has_value()) {
            auto escape = json.substring_view(i, min<size_t>(2, json.length() - i));
            builder.append(escape);
            i += escape.length();
            continue;
        }
        auto length = 6uz;
        if (AK::UnicodeUtils::is_utf16_high_surrogate(*code_unit)) {
            if (auto next = code_unit_at(i + 6); next.has_value() && AK::UnicodeUtils::is_utf16_low_surrogate(*next))
                length = 12;
        }
        if (length == 6 && is_unicode_surrogate(*code_unit))
            builder.append("\\ufffd"sv);
        else
            builder.append(json.substring_view(i, length));
        i += length;
    }
    return JsonValue::from_string(builder.string_view());
}

static Optional<double> number(JsonObject const& object, StringView key)
{
    auto value = object.get(key);
    if (!value.has_value() || !value->is_number())
        return {};
    return value->get_double_with_precision_loss();
}

static int integer_or(JsonObject const& object, StringView key, int fallback)
{
    auto value = number(object, key);
    if (!value.has_value() || !__builtin_isfinite(*value))
        return fallback;
    return static_cast<int>(clamp(AK::round(*value), -2147483647.0, 2147483647.0));
}

ErrorOr<Viewport> viewport_from(JsonObject const& object, Viewport fallback, i64 area_left)
{
    if (area_left < 1)
        return Error::from_string_literal("the other views take all the pixels the server can render");

    auto device_pixel_ratio = fallback.device_pixel_ratio;
    if (object.has("dpr"sv)) {
        auto requested = number(object, "dpr"sv);
        if (!requested.has_value() || !__builtin_isfinite(*requested) || *requested < minimum_device_pixel_ratio || *requested > maximum_device_pixel_ratio)
            return Error::from_string_literal("dpr must be a number from 0.25 to 8");
        device_pixel_ratio = *requested;
    }

    auto area = min(area_left, maximum_viewport_area);
    auto width = clamp(integer_or(object, "width"sv, fallback.size.width().value()), 1, maximum_viewport_dimension);
    width = static_cast<int>(min<i64>(width, area));
    auto height = clamp(integer_or(object, "height"sv, fallback.size.height().value()), 1, maximum_viewport_dimension);
    height = static_cast<int>(min<i64>(height, area / width));
    return Viewport { { width, height }, device_pixel_ratio };
}

ErrorOr<ByteBuffer> encode_control_record(JsonObject const& message)
{
    auto json = message.serialized();
    ByteBuffer record;
    TRY(record.try_ensure_capacity(record_header_size + json.byte_count()));
    TRY(append_record_header(record, RecordKind::Control, json.byte_count()));
    TRY(record.try_append(json.bytes()));
    return record;
}

void RecordReader::feed(ReadonlyBytes bytes)
{
    if (m_has_error)
        return;

    if (m_offset == m_buffer.size()) {
        m_buffer.clear();
        m_offset = 0;
    } else if (m_offset >= 64 * KiB) {
        auto remaining = m_buffer.size() - m_offset;
        __builtin_memmove(m_buffer.data(), m_buffer.data() + m_offset, remaining);
        m_buffer.resize(remaining);
        m_offset = 0;
    }
    m_buffer.append(bytes);
}

Optional<Record> RecordReader::next()
{
    if (m_has_error)
        return {};

    auto available = m_buffer.bytes().slice(m_offset);
    if (available.size() < record_header_size)
        return {};

    u32 length = 0;
    __builtin_memcpy(&length, available.data(), sizeof(length));
    length = AK::convert_between_host_and_little_endian(length);
    auto kind = available[4];

    if (length == 0 || length > maximum_record_length || (kind != to_underlying(RecordKind::Control) && kind != to_underlying(RecordKind::Frame))) {
        m_has_error = true;
        m_buffer.clear();
        m_offset = 0;
        return {};
    }

    auto record_size = sizeof(u32) + length;
    if (available.size() < record_size)
        return {};

    Record record;
    record.kind = static_cast<RecordKind>(kind);
    record.payload.append(available.slice(record_header_size, length - 1));
    m_offset += record_size;
    return record;
}

Optional<KeyCode> key_code_from_name(StringView name)
{
#define __ENUMERATE_KEY_CODE(key, ui_name, code) \
    if (name == #key##sv)                        \
        return KeyCode::Key_##key;
    ENUMERATE_KEY_CODES
#undef __ENUMERATE_KEY_CODE
    return {};
}

KeyModifier modifiers_from_protocol(u32 bits)
{
    auto modifiers = KeyModifier::Mod_None;
    if (bits & 1)
        modifiers |= KeyModifier::Mod_Shift;
    if (bits & 2)
        modifiers |= KeyModifier::Mod_Ctrl;
    if (bits & 4)
        modifiers |= KeyModifier::Mod_Alt;
    if (bits & 8)
        modifiers |= KeyModifier::Mod_Super;
    if (bits & 16)
        modifiers |= KeyModifier::Mod_Keypad;
    return modifiers;
}

Optional<MouseButton> mouse_button_from_name(StringView name)
{
    if (name == "left"sv)
        return MouseButton::Primary;
    if (name == "right"sv)
        return MouseButton::Secondary;
    if (name == "middle"sv)
        return MouseButton::Middle;
    if (name == "back"sv)
        return MouseButton::Backward;
    if (name == "forward"sv)
        return MouseButton::Forward;
    return {};
}

StringView css_cursor_name(Gfx::Cursor const& cursor)
{
    auto const* standard_cursor = cursor.get_pointer<Gfx::StandardCursor>();
    if (!standard_cursor)
        return "default"sv;

    switch (*standard_cursor) {
    case Gfx::StandardCursor::None:
    case Gfx::StandardCursor::Hidden:
        return "none"sv;
    case Gfx::StandardCursor::Arrow:
        return "default"sv;
    case Gfx::StandardCursor::Crosshair:
    case Gfx::StandardCursor::Eyedropper:
        return "crosshair"sv;
    case Gfx::StandardCursor::IBeam:
        return "text"sv;
    case Gfx::StandardCursor::ResizeHorizontal:
        return "ew-resize"sv;
    case Gfx::StandardCursor::ResizeVertical:
        return "ns-resize"sv;
    case Gfx::StandardCursor::ResizeDiagonalTLBR:
        return "nwse-resize"sv;
    case Gfx::StandardCursor::ResizeDiagonalBLTR:
        return "nesw-resize"sv;
    case Gfx::StandardCursor::ResizeColumn:
        return "col-resize"sv;
    case Gfx::StandardCursor::ResizeRow:
        return "row-resize"sv;
    case Gfx::StandardCursor::Hand:
        return "pointer"sv;
    case Gfx::StandardCursor::Help:
        return "help"sv;
    case Gfx::StandardCursor::OpenHand:
        return "grab"sv;
    case Gfx::StandardCursor::Drag:
        return "grabbing"sv;
    case Gfx::StandardCursor::DragCopy:
        return "copy"sv;
    case Gfx::StandardCursor::DragLink:
        return "alias"sv;
    case Gfx::StandardCursor::Move:
        return "move"sv;
    case Gfx::StandardCursor::Wait:
        return "wait"sv;
    case Gfx::StandardCursor::Progress:
        return "progress"sv;
    case Gfx::StandardCursor::Disallowed:
        return "not-allowed"sv;
    case Gfx::StandardCursor::ZoomIn:
        return "zoom-in"sv;
    case Gfx::StandardCursor::ZoomOut:
        return "zoom-out"sv;
    }
    // NB: The cursor comes from a page's process, which can send a value that is none of these.
    return "default"sv;
}

bool is_valid_hint_alphabet(StringView alphabet)
{
    if (alphabet.length() < 2 || alphabet.length() > 36)
        return false;
    for (size_t i = 0; i < alphabet.length(); ++i) {
        auto character = alphabet[i];
        if (!is_ascii_lower_alpha(character) && !is_ascii_digit(character))
            return false;
        if (alphabet.substring_view(0, i).contains(character))
            return false;
    }
    return true;
}

Optional<u64> hint_session_id(JsonValue const& id)
{
    static constexpr double maximum_id = 9007199254740992.0;
    if (!id.is_number())
        return {};
    auto number = id.get_double_with_precision_loss().value_or(AK::NaN<double>);
    if (!(number >= 0) || number >= maximum_id || number != AK::trunc(number))
        return {};
    return static_cast<u64>(number);
}

size_t hint_label_length(size_t alphabet_length, size_t count)
{
    VERIFY(alphabet_length >= 2);
    size_t length = 1;
    for (size_t capacity = alphabet_length; capacity < count; capacity *= alphabet_length)
        ++length;
    return length;
}

bool is_valid_hint_prefix(StringView prefix, StringView alphabet, size_t label_length)
{
    if (prefix.length() > label_length)
        return false;
    for (auto character : prefix) {
        if (!alphabet.contains(character))
            return false;
    }
    return true;
}

Vector<String> hint_labels(StringView alphabet, size_t count)
{
    VERIFY(is_valid_hint_alphabet(alphabet));

    Vector<String> labels;
    if (count == 0)
        return labels;

    auto length = hint_label_length(alphabet.length(), count);

    labels.ensure_capacity(count);
    Vector<char, 16> characters;
    characters.resize(length);
    for (size_t index = 0; index < count; ++index) {
        auto rest = index;
        for (size_t position = length; position > 0; --position) {
            characters[position - 1] = alphabet[rest % alphabet.length()];
            rest /= alphabet.length();
        }
        labels.unchecked_append(MUST(String::from_utf8(StringView { characters.data(), characters.size() })));
    }
    return labels;
}

String hint_label_mask(Vector<String> const& labels, StringView prefix)
{
    StringBuilder mask;
    for (auto const& label : labels)
        mask.append(label.starts_with_bytes(prefix) ? '1' : '0');
    return mask.to_string_without_validation();
}

Optional<size_t> hint_activation_index(JsonValue const& activate, size_t count)
{
    if (!activate.is_number())
        return {};
    auto index = activate.get_double_with_precision_loss().value_or(AK::NaN<double>);
    if (!(index >= 0) || index >= static_cast<double>(count) || index != AK::trunc(index))
        return {};
    return static_cast<size_t>(index);
}

StringView hint_kind_name(HintKind kind)
{
    switch (kind) {
    case HintKind::Link:
        return "link"sv;
    case HintKind::Button:
        return "button"sv;
    case HintKind::Input:
        return "input"sv;
    case HintKind::Other:
        return "other"sv;
    }
    VERIFY_NOT_REACHED();
}

static String hint_text(StringView text)
{
    // NB: JsonParser writes an escaped lone surrogate as WTF-8.
    auto valid = String::from_wtf8_with_replacement_character(text);
    Utf8View view { valid };
    if (view.length() <= maximum_hint_text_length)
        return valid;
    return MUST(String::from_utf8(valid.bytes_as_string_view().substring_view(0, view.byte_offset_of(maximum_hint_text_length))));
}

static double hint_coordinate(JsonObject const& object, StringView key)
{
    // NB: A page can report any number; one beyond what a viewport could be is as useless as none.
    static constexpr double maximum_coordinate = 1e9;
    auto value = object.get(key);
    if (!value.has_value() || !value->is_number())
        return 0;
    auto number = value->get_double_with_precision_loss().value_or(0);
    if (!__builtin_isfinite(number))
        return 0;
    return clamp(number, -maximum_coordinate, maximum_coordinate);
}

Optional<Web::HTML::CrossProcessId> hint_navigable_from_name(StringView name)
{
    auto parts = name.split_view(':', SplitBehavior::KeepEmpty);
    if (parts.size() != 2)
        return {};
    auto namespace_id = parts[0].to_number<u64>(TrimWhitespace::No);
    auto local_id = parts[1].to_number<u64>(TrimWhitespace::No);
    if (!namespace_id.has_value() || !local_id.has_value())
        return {};
    return Web::HTML::CrossProcessId { .namespace_id = *namespace_id, .local_id = *local_id };
}

static Optional<HintItem> parse_hint_item(JsonValue const& value)
{
    if (!value.is_object())
        return {};
    auto const& object = value.as_object();
    auto node = object.get("node"sv);
    if (!node.has_value() || !node->is_integer<i64>())
        return {};

    HintItem item;
    item.node = node->as_integer<i64>();
    auto kind = object.get_string("kind"sv).value_or({});
    if (kind == "link"sv)
        item.kind = HintKind::Link;
    else if (kind == "button"sv)
        item.kind = HintKind::Button;
    else if (kind == "input"sv)
        item.kind = HintKind::Input;

    if (auto text = object.get_string("text"sv); text.has_value())
        item.text = hint_text(*text);

    // NB: The URL is parsed again, so that what goes to the client is an absolute URL whatever the process wrote.
    if (auto url = object.get_string("url"sv); item.kind == HintKind::Link && url.has_value() && url->byte_count() <= maximum_hint_url_length) {
        if (auto parsed_url = URL::Parser::basic_parse(*url); parsed_url.has_value()) {
            auto serialized = parsed_url->serialize();
            if (serialized.byte_count() <= maximum_hint_url_length)
                item.url = move(serialized);
        }
    }

    item.x = hint_coordinate(object, "x"sv);
    item.y = hint_coordinate(object, "y"sv);
    item.width = hint_coordinate(object, "width"sv);
    item.height = hint_coordinate(object, "height"sv);
    return item;
}

ErrorOr<HintAnswer> parse_hint_answer(JsonValue const& answer)
{
    // NB: Every frame of a page could report the frames it shows; more than this many is no page anyone uses.
    static constexpr size_t maximum_frames = 10'000;

    if (!answer.is_object())
        return Error::from_string_literal("The hint answer is not an object");
    auto roots = answer.as_object().get_array("roots"sv);
    auto frames = answer.as_object().get_array("frames"sv);
    if (!roots.has_value() || !frames.has_value())
        return Error::from_string_literal("The hint answer has no roots or frames");

    HintAnswer result;
    size_t item_count = 0;
    for (auto const& root_value : roots->values()) {
        if (!root_value.is_object())
            continue;
        auto const& root_object = root_value.as_object();
        HintRoot root;
        if (auto name = root_object.get_string("navigable"sv); name.has_value()) {
            root.navigable = hint_navigable_from_name(*name);
            if (!root.navigable.has_value())
                continue;
        }
        if (auto name = root_object.get_string("frame"sv); name.has_value()) {
            root.frame = hint_navigable_from_name(*name);
            if (!root.frame.has_value())
                continue;
        }
        if (auto items = root_object.get_array("items"sv); items.has_value()) {
            for (auto const& item_value : items->values()) {
                if (item_count > maximum_hint_count)
                    break;
                if (auto item = parse_hint_item(item_value); item.has_value()) {
                    root.items.append(item.release_value());
                    ++item_count;
                }
            }
        }
        result.roots.append(move(root));
    }

    result.truncated = item_count > maximum_hint_count || answer.as_object().get_bool("truncated"sv).value_or(false);

    for (auto const& frame_value : frames->values()) {
        if (result.frames.size() >= maximum_frames)
            break;
        if (!frame_value.is_object())
            continue;
        auto name = frame_value.as_object().get_string("navigable"sv);
        auto navigable = name.has_value() ? hint_navigable_from_name(*name) : OptionalNone {};
        if (!navigable.has_value())
            continue;
        result.frames.append({ *navigable, frame_value.as_object().get_bool("exposed"sv).value_or(false) });
    }
    return result;
}

HintList merge_hint_answers(Vector<HintAnswerFromProcess> const& answers, Vector<HintNavigable> const& navigables, Gfx::IntSize viewport, double device_pixels_per_css_pixel)
{
    HintList list;
    if (navigables.is_empty())
        return list;

    HashMap<Web::HTML::CrossProcessId, size_t> index_of;
    for (size_t index = 0; index < navigables.size(); ++index)
        index_of.set(navigables[index].id, index);

    // Only the process hosting the parent of a remote navigable says whether it shows it.
    HashTable<size_t> exposed;
    for (auto const& answer : answers) {
        for (auto const& frame : answer.answer.frames) {
            auto index = index_of.get(frame.navigable);
            if (!index.has_value() || !navigables[*index].remote || !navigables[*index].parent.has_value())
                continue;
            if (frame.exposed && navigables[*navigables[*index].parent].host == answer.host)
                exposed.set(*index);
        }
    }

    // The local root that holds a navigable: the nearest inclusive ancestor that is the top-level traversable or remote.
    auto local_root_of = [&](size_t index) {
        while (index != 0 && !navigables[index].remote)
            index = *navigables[index].parent;
        return index;
    };

    struct Document {
        size_t order { 0 };
        size_t host { 0 };
        size_t root { 0 };
        HintRoot const* items;
    };
    Vector<Document> documents;
    for (auto const& answer : answers) {
        for (auto const& root : answer.answer.roots) {
            auto index_or_top_level = [&](Optional<Web::HTML::CrossProcessId> const& id) -> Optional<size_t> {
                if (!id.has_value())
                    return 0;
                return index_of.get(*id).copy();
            };
            auto root_index = index_or_top_level(root.navigable);
            auto frame_index = index_or_top_level(root.frame);
            if (!root_index.has_value() || !frame_index.has_value())
                continue;
            // The process hosts the document, and the local root named holds it.
            if (navigables[*frame_index].host != answer.host || navigables[*root_index].host != answer.host || local_root_of(*frame_index) != *root_index)
                continue;
            if (*root_index != 0 && !navigables[*root_index].remote)
                continue;
            auto shown = true;
            for (Optional<size_t> ancestor = *root_index; ancestor.has_value(); ancestor = navigables[*ancestor].parent) {
                if (navigables[*ancestor].remote)
                    shown &= exposed.contains(*ancestor);
            }
            if (shown)
                documents.append({ *frame_index, answer.host, *root_index, &root });
        }
        list.truncated |= answer.answer.truncated;
    }
    quick_sort(documents, [](auto const& a, auto const& b) { return a.order < b.order; });

    Gfx::IntRect top_level_viewport { {}, viewport };
    for (auto const& document : documents) {
        auto const& root = navigables[document.root];
        for (auto const& item : document.items->items) {
            auto rect = Gfx::DoubleRect { item.x, item.y, item.width, item.height };
            if (document.root != 0)
                rect.intersect(root.visible.to_type<double>());
            rect.translate_by(root.local_root_offset.to_type<double>());
            rect.intersect(top_level_viewport.to_type<double>());
            if (rect.is_empty())
                continue;
            if (list.items.size() == maximum_hint_count) {
                list.truncated = true;
                return list;
            }
            auto listed = item;
            listed.x = rect.x() / device_pixels_per_css_pixel;
            listed.y = rect.y() / device_pixels_per_css_pixel;
            listed.width = rect.width() / device_pixels_per_css_pixel;
            listed.height = rect.height() / device_pixels_per_css_pixel;
            list.items.append({ document.host, move(listed) });
        }
    }
    return list;
}

ErrorOr<OutlineAnswer> parse_outline_answer(JsonObject const& object)
{
    auto text = object.get_string("text"sv);
    auto next_ref = object.get_u64("next_ref"sv);
    if (!text.has_value() || !next_ref.has_value())
        return Error::from_string_literal("an outline needs text and the next ref");

    OutlineAnswer answer { { text.release_value(), {} }, *next_ref };
    auto line_count = answer.part.text.is_empty() ? 0 : answer.part.text.bytes_as_string_view().count('\n') + 1;
    if (auto frames = object.get_array("frames"sv); frames.has_value()) {
        for (auto const& value : frames->values()) {
            if (answer.part.frames.size() == maximum_outline_frames)
                break;
            if (!value.is_object())
                continue;
            auto const& frame = value.as_object();
            auto navigable = frame.get_string("navigable"sv).map([](auto const& name) { return hint_navigable_from_name(name); }).value_or({});
            auto line = frame.get_u64("line"sv);
            auto depth = frame.get_u64("depth"sv);
            if (!navigable.has_value() || !line.has_value() || !depth.has_value() || *line >= line_count || *depth > maximum_outline_depth)
                continue;
            // NB: A line is one element, and the frames come as their lines do.
            if (!answer.part.frames.is_empty() && *line <= answer.part.frames.last().line)
                continue;
            answer.part.frames.append({ *navigable, static_cast<size_t>(*line), static_cast<size_t>(*depth), {} });
        }
    }
    return answer;
}

// Whether the outline has room for the whole part.
// NB: A part comes before the parts of its frames, so following them ends.
static bool append_outline_part(StringBuilder& builder, ReadonlySpan<OutlinePart> parts, size_t index, size_t depth)
{
    auto const& part = parts[index];
    if (part.text.is_empty())
        return true;
    size_t line_number = 0;
    size_t frame_index = 0;
    for (auto line : part.text.bytes_as_string_view().split_view('\n', SplitBehavior::KeepEmpty)) {
        if (builder.length() + depth * 2 + line.length() >= maximum_outline_bytes)
            return false;
        if (!builder.is_empty())
            builder.append('\n');
        builder.append_repeated(' ', depth * 2);
        builder.append(line);
        for (; frame_index < part.frames.size() && part.frames[frame_index].line <= line_number; ++frame_index) {
            auto const& frame = part.frames[frame_index];
            if (frame.line != line_number || !frame.part.has_value() || *frame.part <= index || *frame.part >= parts.size())
                continue;
            if (!append_outline_part(builder, parts, *frame.part, depth + frame.depth))
                return false;
        }
        ++line_number;
    }
    return true;
}

String assemble_outline(ReadonlySpan<OutlinePart> parts)
{
    StringBuilder builder;
    if (!parts.is_empty())
        (void)append_outline_part(builder, parts, 0, 0);
    return MUST(builder.to_string());
}

OutlinePiece piece_of_outline(StringView outline, u64 offset, u64 limit)
{
    auto total = outline.length();
    auto is_in_a_code_point = [&](size_t at) { return at < total && (static_cast<u8>(outline[at]) & 0xc0) == 0x80; };
    auto begin = static_cast<size_t>(min<u64>(offset, total));
    while (is_in_a_code_point(begin))
        ++begin;
    auto end = total - begin <= limit ? total : begin + static_cast<size_t>(limit);
    Optional<u64> next;
    if (end < total) {
        // The text ends with a whole line, unless one line alone is longer.
        if (auto line_end = outline.substring_view(begin, end - begin + 1).find_last('\n'); line_end.has_value()) {
            end = begin + *line_end;
            next = end + 1;
        } else {
            while (end > begin && is_in_a_code_point(end))
                --end;
            // NB: A limit below the length of a code point gives that code point all the same.
            if (end == begin) {
                ++end;
                while (is_in_a_code_point(end))
                    ++end;
            }
            next = end;
        }
    }
    return { outline.substring_view(begin, end - begin), next };
}

}
