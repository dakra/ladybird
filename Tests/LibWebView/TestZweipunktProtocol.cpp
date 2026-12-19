/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Endian.h>
#include <AK/HashTable.h>
#include <AK/JsonArray.h>
#include <AK/Math.h>
#include <AK/StringBuilder.h>
#include <LibTest/TestCase.h>
#include <LibWebView/ZweipunktFrameTurns.h>
#include <LibWebView/ZweipunktProtocol.h>

using namespace WebView::ZweipunktProtocol;
using Web::UIEvents::KeyCode;
using Web::UIEvents::KeyModifier;
using Web::UIEvents::MouseButton;

static ByteBuffer record_with_length(u32 length, u8 kind, ReadonlyBytes payload = {})
{
    ByteBuffer record;
    LittleEndian<u32> little_endian_length { length };
    record.append(&little_endian_length, sizeof(little_endian_length));
    record.append(kind);
    record.append(payload);
    return record;
}

static void feed(RecordReader& reader, ByteBuffer const& bytes)
{
    reader.feed(bytes.bytes());
}

TEST_CASE(record_length_counts_the_kind_byte)
{
    JsonObject message;
    message.set("type"sv, "ping"sv);
    message.set("id"sv, 1);

    auto record = MUST(encode_control_record(message));
    auto expected = "\x17\x00\x00\x00\x01{\"type\":\"ping\",\"id\":1}"sv;
    EXPECT_EQ(StringView { record.bytes() }, expected);
}

TEST_CASE(record_length_is_set_once_the_payload_is_whole)
{
    ByteBuffer record;
    begin_record(record, RecordKind::Frame);
    record.append("abcdef"sv.bytes());
    MUST(finish_record(record));

    ByteBuffer expected;
    MUST(append_record_header(expected, RecordKind::Frame, 6));
    expected.append("abcdef"sv.bytes());
    EXPECT_EQ(record, expected);

    RecordReader reader;
    feed(reader, record);
    auto read = reader.next();
    VERIFY(read.has_value());
    EXPECT(read->kind == RecordKind::Frame);
    EXPECT_EQ(StringView { read->payload.bytes() }, "abcdef"sv);
}

TEST_CASE(a_payload_too_long_for_a_record_is_refused)
{
    ByteBuffer header;
    EXPECT(!append_record_header(header, RecordKind::Control, maximum_record_length - 1).is_error());
    EXPECT(append_record_header(header, RecordKind::Control, maximum_record_length).is_error());

    ByteBuffer record;
    begin_record(record, RecordKind::Frame);
    record.resize(record_header_size + maximum_record_length);
    EXPECT(finish_record(record).is_error());
    record.resize(record_header_size + maximum_record_length - 1);
    EXPECT(!finish_record(record).is_error());

    JsonObject message;
    message.set("type"sv, "state"sv);
    message.set("title"sv, MUST(String::repeated('a', maximum_record_length)));
    EXPECT(encode_control_record(message).is_error());
}

TEST_CASE(records_round_trip_across_feed_boundaries)
{
    ByteBuffer stream;
    Vector<Record> expected;
    for (size_t i = 0; i < 20; ++i) {
        Record record;
        record.kind = i % 3 == 0 ? RecordKind::Frame : RecordKind::Control;
        for (size_t j = 0; j < i * 7; ++j)
            record.payload.append(static_cast<u8>(i * 31 + j));
        MUST(append_record_header(stream, record.kind, record.payload.size()));
        stream.append(record.payload);
        expected.append(move(record));
    }

    for (size_t chunk_size : { 1uz, 2uz, 3uz, 4uz, 5uz, 6uz, 7uz, 13uz, 64uz, 4096uz }) {
        RecordReader reader;
        size_t record_index = 0;
        for (size_t offset = 0; offset < stream.size(); offset += chunk_size) {
            reader.feed(stream.bytes().slice(offset, min(chunk_size, stream.size() - offset)));
            for (auto record = reader.next(); record.has_value(); record = reader.next()) {
                VERIFY(record_index < expected.size());
                EXPECT(record->kind == expected[record_index].kind);
                EXPECT_EQ(record->payload, expected[record_index].payload);
                ++record_index;
            }
        }
        EXPECT(!reader.has_error());
        EXPECT_EQ(record_index, expected.size());
    }
}

TEST_CASE(reader_rejects_bad_records)
{
    {
        RecordReader reader;
        feed(reader, record_with_length(0, 1));
        EXPECT(!reader.next().has_value());
        EXPECT(reader.has_error());
    }
    {
        RecordReader reader;
        feed(reader, record_with_length(maximum_record_length + 1, 1));
        EXPECT(!reader.next().has_value());
        EXPECT(reader.has_error());
    }
    {
        RecordReader reader;
        feed(reader, record_with_length(4, 3, "abc"sv.bytes()));
        EXPECT(!reader.next().has_value());
        EXPECT(reader.has_error());
    }
    {
        RecordReader reader;
        feed(reader, record_with_length(1, 1));
        feed(reader, record_with_length(0, 1));
        auto record = reader.next();
        VERIFY(record.has_value());
        EXPECT(record->payload.is_empty());
        EXPECT(!reader.has_error());
        EXPECT(!reader.next().has_value());
        EXPECT(reader.has_error());

        feed(reader, record_with_length(1, 1));
        EXPECT(!reader.next().has_value());
    }
}

TEST_CASE(frame_header_layout)
{
    ByteBuffer buffer;
    append_frame_header(buffer, { .seq = 0x01020304, .view = 7, .width = 1600, .height = 1000, .dpr = 2.0, .damage_x = 1, .damage_y = 2, .damage_width = 3, .damage_height = 4, .encoding = FrameEncoding::Zstd, .flags = frame_flag_full | frame_flag_more });
    EXPECT_EQ(buffer.size(), frame_header_size);

    u8 const expected[] = {
        0x04, 0x03, 0x02, 0x01, 7, 0, 0, 0, 0x40, 0x06, 0, 0, 0xe8, 0x03, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0x40,
        1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 4, 0, 0, 0,
        1, 3, 0, 0
    };
    EXPECT_EQ(buffer.bytes(), ReadonlyBytes { expected });
}

TEST_CASE(key_names)
{
    EXPECT(key_code_from_name("Return"sv) == KeyCode::Key_Return);
    EXPECT(key_code_from_name("A"sv) == KeyCode::Key_A);
    EXPECT(key_code_from_name("ExclamationPoint"sv) == KeyCode::Key_ExclamationPoint);
    EXPECT(!key_code_from_name("Bogus"sv).has_value());
    EXPECT(!key_code_from_name("!"sv).has_value());
    EXPECT(!key_code_from_name("return"sv).has_value());
}

TEST_CASE(modifiers)
{
    EXPECT(modifiers_from_protocol(0) == KeyModifier::Mod_None);
    EXPECT(modifiers_from_protocol(1) == KeyModifier::Mod_Shift);
    EXPECT(modifiers_from_protocol(2) == KeyModifier::Mod_Ctrl);
    EXPECT(modifiers_from_protocol(4) == KeyModifier::Mod_Alt);
    EXPECT(modifiers_from_protocol(8) == KeyModifier::Mod_Super);
    EXPECT(modifiers_from_protocol(16) == KeyModifier::Mod_Keypad);
    EXPECT(modifiers_from_protocol(1 | 2 | 4 | 8) == (KeyModifier::Mod_Shift | KeyModifier::Mod_Ctrl | KeyModifier::Mod_Alt | KeyModifier::Mod_Super));
    EXPECT(modifiers_from_protocol(32) == KeyModifier::Mod_None);
}

TEST_CASE(mouse_buttons_and_cursors)
{
    EXPECT(mouse_button_from_name("left"sv) == MouseButton::Primary);
    EXPECT(mouse_button_from_name("right"sv) == MouseButton::Secondary);
    EXPECT(mouse_button_from_name("middle"sv) == MouseButton::Middle);
    EXPECT(mouse_button_from_name("back"sv) == MouseButton::Backward);
    EXPECT(mouse_button_from_name("forward"sv) == MouseButton::Forward);
    EXPECT(!mouse_button_from_name("primary"sv).has_value());

    EXPECT_EQ(css_cursor_name(Gfx::StandardCursor::Hand), "pointer"sv);
    EXPECT_EQ(css_cursor_name(Gfx::StandardCursor::IBeam), "text"sv);
    EXPECT_EQ(css_cursor_name(Gfx::StandardCursor::Arrow), "default"sv);
    EXPECT_EQ(css_cursor_name(Gfx::ImageCursor {}), "default"sv);
}

TEST_CASE(hint_alphabets)
{
    EXPECT(is_valid_hint_alphabet("ab"sv));
    EXPECT(is_valid_hint_alphabet("asdfghjkl"sv));
    EXPECT(is_valid_hint_alphabet("abcdefghijklmnopqrstuvwxyz0123456789"sv));
    EXPECT(!is_valid_hint_alphabet(""sv));
    EXPECT(!is_valid_hint_alphabet("a"sv));
    EXPECT(!is_valid_hint_alphabet("aa"sv));
    EXPECT(!is_valid_hint_alphabet("abca"sv));
    EXPECT(!is_valid_hint_alphabet("aB"sv));
    EXPECT(!is_valid_hint_alphabet("a-"sv));
    EXPECT(!is_valid_hint_alphabet("a\""sv));
    EXPECT(!is_valid_hint_alphabet("a\xc3\xa9"sv));
    EXPECT(!is_valid_hint_alphabet("abcdefghijklmnopqrstuvwxyz0123456789a"sv));
}

TEST_CASE(hint_session_ids)
{
    EXPECT_EQ(hint_session_id(0), 0u);
    EXPECT_EQ(hint_session_id(7), 7u);
    EXPECT_EQ(hint_session_id(7.0), 7u);
    EXPECT_EQ(hint_session_id(9007199254740991.0), 9007199254740991u);
    EXPECT(!hint_session_id(9007199254740992.0).has_value());
    EXPECT(!hint_session_id(NumericLimits<u64>::max()).has_value());
    EXPECT(!hint_session_id(-1).has_value());
    EXPECT(!hint_session_id(1.5).has_value());
    EXPECT(!hint_session_id(AK::NaN<double>).has_value());
    EXPECT(!hint_session_id("1"_string).has_value());
    EXPECT(!hint_session_id(JsonValue {}).has_value());
    EXPECT(!hint_session_id(true).has_value());
    EXPECT(!hint_session_id(JsonObject {}).has_value());
}

TEST_CASE(hint_labels_have_the_shortest_common_length)
{
    EXPECT(hint_labels("ab"sv, 0).is_empty());
    EXPECT_EQ(hint_labels("ab"sv, 1), (Vector<String> { "a"_string }));
    EXPECT_EQ(hint_labels("ab"sv, 2), (Vector<String> { "a"_string, "b"_string }));
    EXPECT_EQ(hint_labels("ab"sv, 3), (Vector<String> { "aa"_string, "ab"_string, "ba"_string }));
    EXPECT_EQ(hint_labels("asd"sv, 4), (Vector<String> { "aa"_string, "as"_string, "ad"_string, "sa"_string }));

    for (auto alphabet : { "ab"sv, "asdf"sv, "0123456789"sv, "abcdefghijklmnopqrstuvwxyz0123456789"sv }) {
        for (size_t count : { 1uz, 2uz, 9uz, 10uz, 11uz, 100uz, 999uz, 1000uz }) {
            auto labels = hint_labels(alphabet, count);
            EXPECT_EQ(labels.size(), count);

            size_t length = 1;
            for (size_t capacity = alphabet.length(); capacity < count; capacity *= alphabet.length())
                ++length;

            HashTable<String> distinct;
            for (auto const& label : labels) {
                EXPECT_EQ(label.bytes().size(), length);
                for (auto character : label.bytes())
                    EXPECT(alphabet.contains(static_cast<char>(character)));
                distinct.set(label);
            }
            EXPECT_EQ(distinct.size(), count);
        }
    }
    EXPECT_EQ(hint_labels("ab"sv, 1000)[999], "bbbbbaabbb"_string);
}

TEST_CASE(hint_prefixes)
{
    EXPECT_EQ(hint_label_length(2, 1), 1u);
    EXPECT_EQ(hint_label_length(2, 2), 1u);
    EXPECT_EQ(hint_label_length(2, 3), 2u);
    EXPECT_EQ(hint_label_length(2, 1000), 10u);
    EXPECT_EQ(hint_label_length(36, 1000), 2u);

    EXPECT(is_valid_hint_prefix(""sv, "asdf"sv, 2));
    EXPECT(is_valid_hint_prefix("a"sv, "asdf"sv, 2));
    EXPECT(is_valid_hint_prefix("df"sv, "asdf"sv, 2));
    EXPECT(!is_valid_hint_prefix("aaa"sv, "asdf"sv, 2));
    EXPECT(!is_valid_hint_prefix("q"sv, "asdf"sv, 2));
    EXPECT(!is_valid_hint_prefix("A"sv, "asdf"sv, 2));
    EXPECT(!is_valid_hint_prefix("\""sv, "asdf"sv, 2));
}

TEST_CASE(hint_label_masks)
{
    auto labels = hint_labels("asd"sv, 5);
    EXPECT_EQ(hint_label_mask(labels, ""sv), "11111"_string);
    EXPECT_EQ(hint_label_mask(labels, "a"sv), "11100"_string);
    EXPECT_EQ(hint_label_mask(labels, "sa"sv), "00010"_string);
    EXPECT_EQ(hint_label_mask(labels, "x"sv), "00000"_string);
    EXPECT_EQ(hint_label_mask(labels, "saa"sv), "00000"_string);
    EXPECT_EQ(hint_label_mask(labels, "\"); alert(1); (\""sv), "00000"_string);
}

TEST_CASE(hint_activation_indices)
{
    EXPECT_EQ(hint_activation_index(0, 3), 0u);
    EXPECT_EQ(hint_activation_index(2, 3), 2u);
    EXPECT_EQ(hint_activation_index(2.0, 3), 2u);
    EXPECT(!hint_activation_index(3, 3).has_value());
    EXPECT(!hint_activation_index(-1, 3).has_value());
    EXPECT(!hint_activation_index(0.5, 3).has_value());
    EXPECT(!hint_activation_index(AK::NaN<double>, 3).has_value());
    EXPECT(!hint_activation_index(1e300, 3).has_value());
    EXPECT(!hint_activation_index("0"_string, 3).has_value());
    EXPECT(!hint_activation_index(JsonValue {}, 3).has_value());
    EXPECT(!hint_activation_index(0, 0).has_value());
}

static HintAnswer parse_answer(StringView json)
{
    return MUST(parse_hint_answer(MUST(JsonValue::from_string(json))));
}

TEST_CASE(hint_navigable_names)
{
    auto id = hint_navigable_from_name("2:17"sv);
    VERIFY(id.has_value());
    EXPECT_EQ(id->namespace_id, 2u);
    EXPECT_EQ(id->local_id, 17u);
    EXPECT(hint_navigable_from_name("18446744073709551615:1"sv).has_value());
    EXPECT(!hint_navigable_from_name(""sv).has_value());
    EXPECT(!hint_navigable_from_name("2"sv).has_value());
    EXPECT(!hint_navigable_from_name("2:"sv).has_value());
    EXPECT(!hint_navigable_from_name("2:3:4"sv).has_value());
    EXPECT(!hint_navigable_from_name(" 2:3"sv).has_value());
    EXPECT(!hint_navigable_from_name("-2:3"sv).has_value());
    EXPECT(!hint_navigable_from_name("18446744073709551616:1"sv).has_value());
}

TEST_CASE(hint_answers_are_checked)
{
    EXPECT(parse_hint_answer(JsonValue {}).is_error());
    EXPECT(parse_hint_answer(JsonArray {}).is_error());
    EXPECT(parse_hint_answer(MUST(JsonValue::from_string("{\"roots\":[]}"sv))).is_error());
    EXPECT(parse_hint_answer(MUST(JsonValue::from_string("{\"roots\":7,\"frames\":[]}"sv))).is_error());

    auto empty = parse_answer("{\"roots\":[],\"frames\":[]}"sv);
    EXPECT(empty.roots.is_empty());
    EXPECT(empty.frames.is_empty());

    auto answer = parse_answer(R"~({"roots":[
        {"navigable":null,"frame":null,"items":[
            {"node":5,"kind":"link","text":"Home","url":"https://example.org/a/../b","x":1.5,"y":2,"width":30,"height":10},
            {"node":6,"kind":"button","text":"OK","url":"https://example.org/","x":"1","y":null,"width":1e400,"height":-1},
            {"node":"7","kind":"button"},
            {"node":8,"kind":"input","text":7},
            {"node":9,"kind":"evil","text":"x"},
            {"node":10,"kind":"link","url":"not a url"},
            {"node":11,"kind":"link","url":"javascript:alert(1)"},
            "junk"
        ]},
        {"navigable":"3:4","frame":"3:5","items":[{"node":1,"kind":"other"}]},
        {"navigable":"bad","items":[{"node":2}]},
        {"navigable":"3:4","frame":7,"items":[{"node":3}]},
        "junk"
    ],"frames":[{"navigable":"3:4","exposed":true},7,{"navigable":"3:6"},{"navigable":"x","exposed":true}]})~"sv);

    VERIFY(answer.roots.size() == 3);
    auto const& top = answer.roots[0];
    EXPECT(!top.navigable.has_value());
    EXPECT(!top.frame.has_value());
    VERIFY(top.items.size() == 6);

    auto const& link = top.items[0];
    EXPECT_EQ(link.node, 5);
    EXPECT(link.kind == HintKind::Link);
    EXPECT_EQ(link.text, "Home"_string);
    EXPECT_EQ(link.url, "https://example.org/b"_string);
    EXPECT_EQ(link.x, 1.5);
    EXPECT_EQ(link.y, 2.0);
    EXPECT_EQ(link.width, 30.0);
    EXPECT_EQ(link.height, 10.0);

    auto const& button = top.items[1];
    EXPECT(button.kind == HintKind::Button);
    EXPECT(!button.url.has_value());
    EXPECT_EQ(button.x, 0.0);
    EXPECT_EQ(button.y, 0.0);
    EXPECT_EQ(button.height, -1.0);

    EXPECT_EQ(top.items[2].node, 8);
    EXPECT(top.items[2].kind == HintKind::Input);
    EXPECT(top.items[2].text.is_empty());
    EXPECT(top.items[3].kind == HintKind::Other);
    EXPECT(!top.items[4].url.has_value());
    EXPECT_EQ(top.items[5].url, "javascript:alert(1)"_string);
    EXPECT_EQ(hint_kind_name(top.items[3].kind), "other"sv);

    auto const& frame_root = answer.roots[1];
    EXPECT_EQ(frame_root.navigable->local_id, 4u);
    EXPECT_EQ(frame_root.frame->local_id, 5u);
    // A frame name that is no name is the top-level document's, which only the page displaying the tab may list.
    EXPECT(!answer.roots[2].frame.has_value());

    VERIFY(answer.frames.size() == 2);
    EXPECT(answer.frames[0].exposed);
    EXPECT_EQ(answer.frames[1].navigable.local_id, 6u);
    EXPECT(!answer.frames[1].exposed);
}

TEST_CASE(hint_answers_are_bounded)
{
    StringBuilder json;
    json.append("{\"frames\":[],\"roots\":[{\"items\":["sv);
    for (size_t i = 0; i < maximum_hint_count + 5; ++i) {
        if (i != 0)
            json.append(',');
        json.appendff("{{\"node\":{},\"kind\":\"link\",\"text\":\"{}\",\"url\":\"https://example.org/{}\",\"x\":1e300}}", i, MUST(String::repeated('t', 300)), MUST(String::repeated('p', i == 0 ? maximum_hint_url_length : 10)));
    }
    json.append("]},{\"items\":[{\"node\":1}]}]}"sv);

    auto answer = parse_answer(json.string_view());
    VERIFY(answer.roots.size() == 2);
    EXPECT_EQ(answer.roots[0].items.size(), maximum_hint_count + 1);
    EXPECT(answer.roots[1].items.is_empty());
    EXPECT_EQ(answer.roots[0].items[0].text.bytes().size(), maximum_hint_text_length);
    EXPECT(!answer.roots[0].items[0].url.has_value());
    EXPECT(answer.roots[0].items[1].url.has_value());
    EXPECT_EQ(answer.roots[0].items[1].x, 1e9);

    // Text is cut at a code point, and a lone surrogate becomes a replacement character.
    StringBuilder text;
    for (size_t i = 0; i < maximum_hint_text_length + 3; ++i)
        text.append("\xc3\xa9"sv);
    auto cut = parse_answer(MUST(String::formatted("{{\"frames\":[],\"roots\":[{{\"items\":[{{\"node\":1,\"text\":\"{}\"}},{{\"node\":2,\"text\":\"a\\ud800b\"}}]}}]}}", text.string_view())));
    EXPECT_EQ(cut.roots[0].items[0].text.bytes().size(), maximum_hint_text_length * 2);
    EXPECT_EQ(cut.roots[0].items[1].text, "a�b"_string);
}

static Web::HTML::CrossProcessId navigable_id(u64 local_id)
{
    return { .namespace_id = 1, .local_id = local_id };
}

static HintItem hint_item(i64 node, double x, double y, double width = 10, double height = 10)
{
    HintItem item;
    item.node = node;
    item.x = x;
    item.y = y;
    item.width = width;
    item.height = height;
    return item;
}

// The top-level document (host 0) holds frame A of another site (host 1), which holds frame B of its own site and frame
// D of the top-level document's site (host 0 again); the top-level document also holds frame C (host 2).
static Vector<HintNavigable> example_navigables()
{
    return {
        { navigable_id(10), {}, 0, false, {}, {} },
        { navigable_id(11), 0, 1, true, { 100, 50 }, { 0, 0, 200, 100 } },
        { navigable_id(12), 1, 1, false, { 100, 50 }, {} },
        { navigable_id(14), 1, 0, true, { 120, 70 }, { 0, 0, 50, 50 } },
        { navigable_id(13), 0, 2, true, { 400, 0 }, { 0, 0, 50, 50 } },
    };
}

TEST_CASE(hint_answers_are_merged_in_tree_order)
{
    HintAnswer top_level;
    top_level.roots.append({ {}, {}, { hint_item(1, 0, 0) } });
    top_level.roots.append({ navigable_id(14), navigable_id(14), { hint_item(4, 10, 10) } });
    top_level.frames.append({ navigable_id(11), true });
    top_level.frames.append({ navigable_id(13), true });

    HintAnswer frame;
    frame.roots.append({ navigable_id(11), navigable_id(12), { hint_item(3, 20, 20) } });
    frame.roots.append({ navigable_id(11), navigable_id(11), { hint_item(2, 190, 0, 20, 20), hint_item(5, 300, 0) } });
    frame.frames.append({ navigable_id(14), true });

    auto list = merge_hint_answers({ { 0, top_level }, { 1, frame } }, example_navigables(), { 800, 600 }, 2);
    VERIFY(list.items.size() == 4);
    EXPECT(!list.truncated);
    EXPECT_EQ(list.items[0].item.node, 1);
    EXPECT_EQ(list.items[0].host, 0u);
    // In the frame's visible part, moved by its offset, in CSS pixels.
    EXPECT_EQ(list.items[1].item.node, 2);
    EXPECT_EQ(list.items[1].host, 1u);
    EXPECT_EQ(list.items[1].item.x, 145.0);
    EXPECT_EQ(list.items[1].item.y, 25.0);
    EXPECT_EQ(list.items[1].item.width, 5.0);
    EXPECT_EQ(list.items[1].item.height, 10.0);
    EXPECT_EQ(list.items[2].item.node, 3);
    EXPECT_EQ(list.items[3].item.node, 4);
    EXPECT_EQ(list.items[3].host, 0u);
    EXPECT_EQ(list.items[3].item.x, 65.0);
}

TEST_CASE(hint_answers_speak_only_for_what_their_process_hosts)
{
    HintAnswer top_level;
    top_level.roots.append({ {}, {}, { hint_item(1, 0, 0) } });
    // Frame D's parent is in host 1, which alone says whether D shows; and the items of frame C are host 2's to report.
    top_level.roots.append({ navigable_id(14), navigable_id(14), { hint_item(4, 10, 10) } });
    top_level.roots.append({ navigable_id(13), navigable_id(13), { hint_item(6, 0, 0) } });
    top_level.frames.append({ navigable_id(11), true });
    top_level.frames.append({ navigable_id(13), true });
    top_level.frames.append({ navigable_id(14), true });

    HintAnswer frame;
    // A document of host 1 named under a local root that does not hold it, and the top-level document.
    frame.roots.append({ navigable_id(14), navigable_id(12), { hint_item(7, 0, 0) } });
    frame.roots.append({ {}, {}, { hint_item(8, 0, 0) } });
    frame.roots.append({ navigable_id(11), navigable_id(11), { hint_item(2, 0, 0) } });
    frame.frames.append({ navigable_id(14), false });
    frame.truncated = true;

    auto list = merge_hint_answers({ { 0, top_level }, { 1, frame } }, example_navigables(), { 800, 600 }, 1);
    VERIFY(list.items.size() == 2);
    EXPECT_EQ(list.items[0].item.node, 1);
    EXPECT_EQ(list.items[1].item.node, 2);
    EXPECT(list.truncated);

    // A frame whose parent's process did not say it shows lists nothing, nor does anything in it.
    HintAnswer silent_parent;
    silent_parent.roots.append({ {}, {}, { hint_item(1, 0, 0) } });
    silent_parent.roots.append({ navigable_id(14), navigable_id(14), { hint_item(4, 10, 10) } });
    auto without_frames = merge_hint_answers({ { 0, silent_parent } }, example_navigables(), { 800, 600 }, 1);
    VERIFY(without_frames.items.size() == 1);
    EXPECT_EQ(without_frames.items[0].item.node, 1);
}

TEST_CASE(hint_answers_are_cut_to_the_viewport_and_the_limit)
{
    HintAnswer top_level;
    Vector<HintItem> items;
    items.append(hint_item(1, -20, -20, 10, 10));
    items.append(hint_item(2, 795, 595, 10, 10));
    for (size_t i = 0; i < maximum_hint_count + 2; ++i)
        items.append(hint_item(100 + i, 0, 0));
    top_level.roots.append({ {}, {}, move(items) });
    auto list = merge_hint_answers({ { 0, top_level } }, example_navigables(), { 800, 600 }, 1);
    EXPECT_EQ(list.items.size(), maximum_hint_count);
    EXPECT(list.truncated);
    EXPECT_EQ(list.items[0].item.node, 2);
    EXPECT_EQ(list.items[0].item.width, 5.0);
}

TEST_CASE(viewports_are_brought_within_limits)
{
    auto parse = [](StringView json) { return viewport_from(MUST(JsonValue::from_string(json)).as_object(), { { 800, 600 }, 1.0 }); };

    auto fallback = MUST(parse("{}"sv));
    EXPECT_EQ(fallback.size, Web::DevicePixelSize(800, 600));
    EXPECT_EQ(fallback.device_pixel_ratio, 1.0);

    auto given = MUST(parse("{\"width\":1600,\"height\":1000,\"dpr\":2}"sv));
    EXPECT_EQ(given.size, Web::DevicePixelSize(1600, 1000));
    EXPECT_EQ(given.device_pixel_ratio, 2.0);

    EXPECT_EQ(MUST(parse("{\"width\":100000,\"height\":300}"sv)).size, Web::DevicePixelSize(maximum_viewport_dimension, 300));
    EXPECT_EQ(MUST(parse("{\"width\":16000,\"height\":16000}"sv)).size, Web::DevicePixelSize(16000, 4000));
    EXPECT_EQ(MUST(parse("{\"width\":-5,\"height\":0}"sv)).size, Web::DevicePixelSize(1, 1));
    EXPECT_EQ(MUST(parse("{\"width\":\"wide\",\"height\":1e300}"sv)).size, Web::DevicePixelSize(800, maximum_viewport_dimension));

    EXPECT(parse("{\"dpr\":0}"sv).is_error());
    EXPECT(parse("{\"dpr\":8.5}"sv).is_error());
    EXPECT(parse("{\"dpr\":\"2\"}"sv).is_error());
    EXPECT(parse("{\"dpr\":null}"sv).is_error());
    EXPECT_EQ(MUST(parse("{\"dpr\":0.25}"sv)).device_pixel_ratio, 0.25);
}

TEST_CASE(viewports_share_an_area)
{
    auto parse = [](StringView json, i64 area_left) {
        return viewport_from(MUST(JsonValue::from_string(json)).as_object(), { { 800, 600 }, 1.0 }, area_left);
    };

    EXPECT_EQ(maximum_total_viewport_area, 4 * maximum_viewport_area);
    EXPECT_EQ(MUST(parse("{\"width\":1000,\"height\":1000}"sv, maximum_total_viewport_area)).size, Web::DevicePixelSize(1000, 1000));
    EXPECT_EQ(MUST(parse("{\"width\":16000,\"height\":16000}"sv, maximum_total_viewport_area)).size, Web::DevicePixelSize(16000, 4000));
    EXPECT_EQ(MUST(parse("{\"width\":1000,\"height\":1000}"sv, 500'000)).size, Web::DevicePixelSize(1000, 500));
    EXPECT_EQ(MUST(parse("{\"width\":1000,\"height\":1000}"sv, 10)).size, Web::DevicePixelSize(10, 1));
    EXPECT_EQ(MUST(parse("{}"sv, 1)).size, Web::DevicePixelSize(1, 1));
    EXPECT(parse("{}"sv, 0).is_error());
    EXPECT(parse("{}"sv, -5).is_error());
}

namespace {

struct Turns {
    explicit Turns(size_t budget = 100)
        : turns(budget)
    {
        turns.on_turn = [this](u32 view) { told.append(view); };
    }

    Vector<u32> take_told() { return move(told); }

    WebView::ZweipunktFrameTurns turns;
    Vector<u32> told;
};

}

TEST_CASE(frame_turns_are_given_in_the_order_views_wait)
{
    Turns t;
    EXPECT(t.turns.begin_turn(1, 0));
    t.turns.end_turn(1, false);
    EXPECT(t.turns.begin_turn(2, 0));
    t.turns.end_turn(2, false);

    // Over the budget, every view waits, in the order it asked.
    EXPECT(!t.turns.begin_turn(3, 100));
    EXPECT(!t.turns.begin_turn(1, 100));
    EXPECT(!t.turns.begin_turn(3, 100));
    EXPECT_EQ(t.turns.waiting_views(), (Vector<u32> { 3, 1 }));

    // Below it, the longest waiting goes first, and the others are told to ask again once it is done.
    t.turns.connection_wrote(150);
    EXPECT(t.take_told().is_empty());
    t.turns.connection_wrote(99);
    EXPECT_EQ(t.take_told(), (Vector<u32> { 3, 1 }));
    EXPECT(!t.turns.begin_turn(1, 0));
    EXPECT(t.turns.begin_turn(3, 0));
    EXPECT_EQ(t.turns.waiting_views(), (Vector<u32> { 1 }));
    t.turns.end_turn(3, false);
    EXPECT_EQ(t.take_told(), (Vector<u32> { 1 }));
    EXPECT(t.turns.begin_turn(1, 0));
    t.turns.end_turn(1, false);
    EXPECT(t.turns.waiting_views().is_empty());
}

TEST_CASE(frame_turns_are_handed_on_however_they_end)
{
    Turns t;
    EXPECT(!t.turns.begin_turn(1, 100));
    EXPECT(!t.turns.begin_turn(2, 100));
    t.turns.connection_wrote(0);
    t.take_told();

    // A view that had its turn and sent nothing, as its frame was empty or did not encode, hands it on.
    EXPECT(t.turns.begin_turn(1, 0));
    t.turns.end_turn(1, false);
    EXPECT_EQ(t.take_told(), (Vector<u32> { 2 }));

    // A view at the head of the queue that has nothing to send any more hands it on too.
    EXPECT(!t.turns.begin_turn(3, 100));
    EXPECT(!t.turns.begin_turn(4, 100));
    EXPECT_EQ(t.turns.waiting_views(), (Vector<u32> { 2, 3, 4 }));
    t.turns.stop_waiting(3);
    EXPECT(t.take_told().is_empty());
    t.turns.stop_waiting(2);
    EXPECT_EQ(t.take_told(), (Vector<u32> { 4 }));
    t.turns.stop_waiting(7);
    EXPECT(t.take_told().is_empty());

    // A turn that was not ended is, when the next one begins.
    EXPECT(t.turns.begin_turn(4, 0));
    EXPECT(t.turns.begin_turn(5, 0));
    t.turns.end_turn(5, false);
}

TEST_CASE(frame_turns_keep_bands_together)
{
    Turns t;
    EXPECT(t.turns.begin_turn(1, 0));
    t.turns.end_turn(1, true);
    EXPECT_EQ(t.turns.view_sending_bands(), 1u);
    EXPECT(t.take_told().is_empty());

    // Others wait until the frame is over, even with room on the connection.
    EXPECT(!t.turns.begin_turn(2, 0));
    EXPECT(!t.turns.begin_turn(3, 0));
    t.turns.connection_wrote(0);
    EXPECT(t.take_told().is_empty());

    // The view sending bands goes on, but not beyond the budget either.
    EXPECT(!t.turns.begin_turn(1, 100));
    EXPECT_EQ(t.turns.waiting_views(), (Vector<u32> { 2, 3, 1 }));
    t.turns.connection_wrote(10);
    EXPECT_EQ(t.take_told(), (Vector<u32> { 1 }));
    EXPECT(t.turns.begin_turn(1, 10));
    t.turns.end_turn(1, true);
    EXPECT(t.turns.begin_turn(1, 10));
    t.turns.end_turn(1, false);
    EXPECT(!t.turns.view_sending_bands().has_value());
    EXPECT_EQ(t.take_told(), (Vector<u32> { 2, 3 }));
    EXPECT(t.turns.begin_turn(2, 0));
    t.turns.end_turn(2, false);
}

TEST_CASE(frame_turns_go_on_without_a_view_that_stops_sending)
{
    // Hidden, closed, or crashed between the bands of its frame.
    Turns t;
    EXPECT(t.turns.begin_turn(1, 0));
    t.turns.end_turn(1, true);
    EXPECT(!t.turns.begin_turn(2, 0));
    t.turns.stop_sending(1);
    EXPECT(!t.turns.view_sending_bands().has_value());
    EXPECT_EQ(t.take_told(), (Vector<u32> { 2 }));
    EXPECT(t.turns.begin_turn(2, 0));
    t.turns.end_turn(2, false);

    // Waiting, while the bands of another frame go out.
    EXPECT(t.turns.begin_turn(3, 0));
    t.turns.end_turn(3, true);
    EXPECT(!t.turns.begin_turn(1, 0));
    EXPECT(!t.turns.begin_turn(2, 0));
    t.turns.stop_sending(1);
    EXPECT_EQ(t.turns.waiting_views(), (Vector<u32> { 2 }));
    EXPECT(t.take_told().is_empty());
    t.turns.stop_sending(3);
    EXPECT_EQ(t.take_told(), (Vector<u32> { 2 }));

    // Waiting at the head of the queue.
    EXPECT(!t.turns.begin_turn(4, 100));
    EXPECT_EQ(t.turns.waiting_views(), (Vector<u32> { 2, 4 }));
    t.take_told();
    t.turns.stop_sending(2);
    EXPECT_EQ(t.take_told(), (Vector<u32> { 4 }));
    EXPECT(t.turns.begin_turn(4, 0));
    t.turns.end_turn(4, false);
}

TEST_CASE(frame_turns_start_over_with_a_new_client)
{
    Turns t;
    EXPECT(t.turns.begin_turn(1, 0));
    t.turns.end_turn(1, true);
    EXPECT(!t.turns.begin_turn(2, 0));
    t.turns.reset();
    EXPECT(!t.turns.view_sending_bands().has_value());
    EXPECT(t.turns.waiting_views().is_empty());
    EXPECT(t.turns.begin_turn(2, 0));
    t.turns.end_turn(2, false);
    EXPECT(t.turns.begin_turn(1, 0));
    t.turns.end_turn(1, false);
}

TEST_CASE(wire_text_is_valid_and_bounded)
{
    EXPECT_EQ(wire_text("héllo"sv), "héllo"_string);
    EXPECT_EQ(wire_text("a\xff"
                        "b"sv),
        "a�b"_string);

    auto long_text = MUST(String::repeated('a', maximum_text_bytes + 10));
    EXPECT_EQ(wire_text(long_text).byte_count(), maximum_text_bytes);

    // A multi-byte character that does not fit whole is left out.
    StringBuilder builder;
    builder.append(MUST(String::repeated('a', maximum_text_bytes - 1)));
    builder.append("é"sv);
    EXPECT_EQ(wire_text(builder.string_view()).byte_count(), maximum_text_bytes - 1);
}

static ErrorOr<Eval> eval_of(StringView message)
{
    return eval_from(MUST(JsonValue::from_string(message)).as_object());
}

TEST_CASE(evals_have_a_source_and_a_timeout)
{
    auto eval = MUST(eval_of(R"({"source":"document.title"})"sv));
    EXPECT_EQ(eval.source, "document.title"_string);
    EXPECT_EQ(eval.timeout.to_milliseconds(), default_eval_timeout_in_milliseconds);

    EXPECT_EQ(MUST(eval_of(R"({"source":"1","timeout":250})"sv)).timeout.to_milliseconds(), 250);
    EXPECT_EQ(MUST(eval_of(R"({"source":"1","timeout":-5})"sv)).timeout.to_milliseconds(), 1);
    EXPECT_EQ(MUST(eval_of(R"({"source":"1","timeout":1e300})"sv)).timeout.to_milliseconds(), maximum_eval_timeout_in_milliseconds);

    EXPECT(eval_of("{}"sv).is_error());
    EXPECT(eval_of(R"({"source":5})"sv).is_error());
    EXPECT(eval_of(R"({"source":"1","timeout":"soon"})"sv).is_error());
    EXPECT(eval_of(R"({"source":"1","args":{}})"sv).is_error());
}

TEST_CASE(evals_print_when_asked)
{
    EXPECT(!MUST(eval_of(R"({"source":"1"})"sv)).print);
    EXPECT(!MUST(eval_of(R"({"source":"1","print":null})"sv)).print);
    EXPECT(!MUST(eval_of(R"({"source":"1","print":false})"sv)).print);
    EXPECT(MUST(eval_of(R"({"source":"1","print":true})"sv)).print);
    EXPECT(eval_of(R"({"source":"1","print":1})"sv).is_error());
}

static ErrorOr<ElementRequest> element_request_of(StringView type, StringView message)
{
    return element_request_from(type, MUST(JsonValue::from_string(message)).as_object());
}

TEST_CASE(element_requests_have_a_selector_and_a_timeout)
{
    auto click = MUST(element_request_of("click"sv, R"({"selector":"a.next","text":"ignored"})"sv));
    EXPECT_EQ(click.selector, "a.next"_string);
    EXPECT(!click.ref.has_value());
    EXPECT(click.text.is_empty());
    EXPECT_EQ(click.timeout.to_milliseconds(), default_eval_timeout_in_milliseconds);

    auto fill = MUST(element_request_of("fill"sv, R"({"selector":"#q","text":"é\n","timeout":250})"sv));
    EXPECT_EQ(fill.text, "é\n"_string);
    EXPECT_EQ(fill.timeout.to_milliseconds(), 250);
    EXPECT_EQ(MUST(element_request_of("wait_for"sv, R"({"selector":"","timeout":0})"sv)).timeout.to_milliseconds(), 1);

    EXPECT_EQ(MUST(element_request_of("wait_for_load"sv, R"({"timeout":250})"sv)).timeout.to_milliseconds(), 250);

    EXPECT(element_request_of("wait_for_load"sv, R"({"timeout":"soon"})"sv).is_error());
    EXPECT_EQ(MUST(element_request_of("dialog_closed"sv, R"({"id":1,"timeout":250})"sv)).timeout.to_milliseconds(), 250);
    EXPECT(element_request_of("dialog_closed"sv, R"({"id":1,"timeout":"soon"})"sv).is_error());
    EXPECT(element_request_of("click"sv, "{}"sv).is_error());
    EXPECT(element_request_of("wait_for"sv, R"({"selector":["a"]})"sv).is_error());
    EXPECT(element_request_of("fill"sv, R"({"selector":"#q"})"sv).is_error());
    EXPECT(element_request_of("fill"sv, R"({"selector":"#q","text":null})"sv).is_error());
    EXPECT(element_request_of("click"sv, R"({"selector":"a","timeout":"soon"})"sv).is_error());
}

TEST_CASE(element_requests_have_a_ref_in_place_of_a_selector)
{
    EXPECT_EQ(ref_from("e1"sv), 1u);
    EXPECT_EQ(ref_from("e0"sv), 0u);
    EXPECT_EQ(ref_from("e007"sv), 7u);
    EXPECT_EQ(ref_from("e18446744073709551615"sv), 18446744073709551615ull);
    for (auto ref : { ""sv, "e"sv, "12"sv, "E12"sv, "e-1"sv, "e+1"sv, "e1.5"sv, "e 1"sv, "e1 "sv, "e\xd9\xa1"sv, "e18446744073709551616"sv })
        EXPECT(!ref_from(ref).has_value());

    auto fill = MUST(element_request_of("fill"sv, R"({"ref":"e12","text":"x"})"sv));
    EXPECT_EQ(fill.ref, 12u);
    EXPECT(!fill.selector.has_value());
    EXPECT_EQ(fill.text, "x"_string);
    EXPECT_EQ(MUST(element_request_of("screenshot"sv, R"({"kind":"element","ref":"e3"})"sv)).ref, 3u);

    EXPECT(element_request_of("click"sv, R"({"ref":"e1","selector":"a"})"sv).is_error());
    EXPECT(element_request_of("click"sv, R"({"ref":"e1","selector":null})"sv).is_error());
    EXPECT(element_request_of("click"sv, R"({"ref":12})"sv).is_error());
    EXPECT(element_request_of("click"sv, R"({"ref":"12"})"sv).is_error());
    EXPECT(element_request_of("wait_for"sv, R"({"ref":null})"sv).is_error());
    EXPECT(element_request_of("fill"sv, R"({"ref":"e1"})"sv).is_error());
}

TEST_CASE(fill_requests_with_keys_have_a_key_for_each_character)
{
    EXPECT(MUST(element_request_of("fill"sv, R"({"selector":"#q","text":"aB"})"sv)).keys.is_empty());
    EXPECT(MUST(element_request_of("fill"sv, R"({"selector":"#q","text":"aB","keys":false})"sv)).keys.is_empty());

    auto typed = MUST(element_request_of("fill"sv, R"({"selector":"#q","text":"aB é\n~","keys":true})"sv));
    EXPECT_EQ(typed.text, "aB é\n~"_string);
    EXPECT_EQ(typed.keys.size(), 6u);
    EXPECT_EQ(typed.keys[5].code_point, 0x7eu);
    EXPECT(typed.keys[0].code == KeyCode::Key_A);
    EXPECT_EQ(typed.keys[0].code_point, 0x61u);
    EXPECT(typed.keys[1].code == KeyCode::Key_B);
    EXPECT_EQ(typed.keys[1].code_point, 0x42u);
    EXPECT(typed.keys[2].code == KeyCode::Key_Space);
    EXPECT(typed.keys[3].code == KeyCode::Key_Invalid);
    EXPECT_EQ(typed.keys[3].code_point, 0xe9u);
    EXPECT(typed.keys[4].code == KeyCode::Key_Return);

    // No text is the key that deletes what the field holds.
    auto emptied = MUST(element_request_of("fill"sv, R"({"selector":"#q","text":"","keys":true})"sv));
    EXPECT_EQ(emptied.keys.size(), 1u);
    EXPECT(emptied.keys[0].code == KeyCode::Key_Backspace);

    EXPECT(element_request_of("fill"sv, R"({"selector":"#q","text":"a","keys":1})"sv).is_error());
    EXPECT(element_request_of("fill"sv, R"({"selector":"#q","text":"a","keys":null})"sv).is_error());
    EXPECT(element_request_of("fill"sv, R"({"selector":"#q","text":"a\rb","keys":true})"sv).is_error());
    EXPECT(element_request_of("fill"sv, R"({"selector":"#q","text":"a\u001bb","keys":true})"sv).is_error());
    // A tab and a backspace are keys, which would do to the page what the text does not say.
    EXPECT(element_request_of("fill"sv, R"({"selector":"#q","text":"a\tb","keys":true})"sv).is_error());
    EXPECT(element_request_of("fill"sv, R"({"selector":"#q","text":"a\bb","keys":true})"sv).is_error());
    EXPECT(!element_request_of("fill"sv, R"({"selector":"#q","text":"a\rb"})"sv).is_error());
}

TEST_CASE(press_requests_have_a_key)
{
    auto return_key = key_from("Return"sv).release_value();
    EXPECT(return_key.code == KeyCode::Key_Return);
    EXPECT_EQ(return_key.code_point, 10u);
    EXPECT_EQ(key_from("Tab"sv)->code_point, 9u);
    EXPECT_EQ(key_from("Backspace"sv)->code_point, 8u);
    EXPECT_EQ(key_from("Escape"sv)->code_point, 27u);
    EXPECT_EQ(key_from("Delete"sv)->code_point, 127u);
    EXPECT_EQ(key_from("Space"sv)->code_point, 32u);
    EXPECT(key_from("F5"sv)->code == KeyCode::Key_F5);
    EXPECT_EQ(key_from("F5"sv)->code_point, 0u);
    EXPECT_EQ(key_from("Left"sv)->code_point, 0u);

    // One character is the key that types it.
    EXPECT(key_from("a"sv)->code == KeyCode::Key_A);
    EXPECT_EQ(key_from("a"sv)->code_point, 0x61u);
    EXPECT(key_from("A"sv)->code == KeyCode::Key_A);
    EXPECT_EQ(key_from("A"sv)->code_point, 0x41u);
    EXPECT(key_from("5"sv)->code == KeyCode::Key_5);
    EXPECT_EQ(key_from("5"sv)->code_point, 0x35u);
    EXPECT_EQ(key_from("é"sv)->code_point, 0xe9u);
    EXPECT(key_from("é"sv)->code == KeyCode::Key_Invalid);

    EXPECT_EQ(key_from("€"sv)->code_point, 0x20acu);
    EXPECT_EQ(key_from("😀"sv)->code_point, 0x1f600u);
    EXPECT(key_from("\n"sv)->code == KeyCode::Key_Return);

    EXPECT(!key_from(""sv).has_value());
    EXPECT(!key_from("return"sv).has_value());
    EXPECT(!key_from("ab"sv).has_value());
    EXPECT(!key_from("Invalid"sv).has_value());
    EXPECT(!key_from("\r"sv).has_value());
    EXPECT(!key_from("\x1b"sv).has_value());
    EXPECT(!key_from("\xc2\x85"sv).has_value());

    auto press = MUST(element_request_of("press"sv, R"({"key":"Return","modifiers":3,"timeout":250})"sv));
    EXPECT(!press.selector.has_value());
    EXPECT(!press.ref.has_value());
    EXPECT(press.key.code == KeyCode::Key_Return);
    EXPECT(press.modifiers == (KeyModifier::Mod_Shift | KeyModifier::Mod_Ctrl));
    EXPECT_EQ(press.timeout.to_milliseconds(), 250);
    EXPECT_EQ(MUST(element_request_of("press"sv, R"({"key":"a","selector":"#q"})"sv)).selector, "#q"_string);
    EXPECT_EQ(MUST(element_request_of("press"sv, R"({"key":"a","ref":"e4"})"sv)).ref, 4u);
    EXPECT(MUST(element_request_of("press"sv, R"({"key":"a","modifiers":"2"})"sv)).modifiers == KeyModifier::Mod_None);

    EXPECT(element_request_of("press"sv, "{}"sv).is_error());
    EXPECT(element_request_of("press"sv, R"({"key":""})"sv).is_error());
    EXPECT(element_request_of("press"sv, R"({"key":13})"sv).is_error());
    EXPECT(element_request_of("press"sv, R"({"key":"NoSuchKey"})"sv).is_error());
    EXPECT(element_request_of("press"sv, R"({"key":"a","selector":7})"sv).is_error());
    EXPECT(element_request_of("press"sv, R"({"key":"a","selector":"#q","ref":"e4"})"sv).is_error());

    // The pointer goes over an element, and a step through the history has none.
    EXPECT_EQ(MUST(element_request_of("hover"sv, R"({"selector":"#menu"})"sv)).selector, "#menu"_string);
    EXPECT(element_request_of("hover"sv, "{}"sv).is_error());
    EXPECT_EQ(MUST(element_request_of("history"sv, R"({"delta":-1,"timeout":250})"sv)).timeout.to_milliseconds(), 250);
    EXPECT(element_request_of("history"sv, R"({"delta":-1,"timeout":"soon"})"sv).is_error());
}

TEST_CASE(snapshot_requests_have_a_part_of_the_outline)
{
    auto whole = MUST(element_request_of("request_snapshot"sv, "{}"sv));
    EXPECT(!whole.selector.has_value());
    EXPECT(!whole.ref.has_value());
    EXPECT_EQ(whole.offset, 0u);
    EXPECT_EQ(whole.limit, default_snapshot_bytes);
    EXPECT_EQ(whole.timeout.to_milliseconds(), default_eval_timeout_in_milliseconds);

    auto part = MUST(element_request_of("request_snapshot"sv, R"({"selector":"main","offset":16000,"limit":500,"timeout":250})"sv));
    EXPECT_EQ(part.selector, "main"_string);
    EXPECT_EQ(part.offset, 16000u);
    EXPECT_EQ(part.limit, 500u);
    EXPECT_EQ(part.timeout.to_milliseconds(), 250);
    EXPECT_EQ(MUST(element_request_of("request_snapshot"sv, R"({"ref":"e7","limit":18446744073709551615})"sv)).limit, maximum_snapshot_bytes);
    EXPECT_EQ(MUST(element_request_of("request_snapshot"sv, R"({"ref":"e7"})"sv)).ref, 7u);
    // A whole number is one however it is written.
    auto written = MUST(element_request_of("request_snapshot"sv, R"({"offset":1e3,"limit":2.0})"sv));
    EXPECT_EQ(written.offset, 1000u);
    EXPECT_EQ(written.limit, 2u);

    for (auto message : { R"({"selector":7})"sv, R"({"selector":null})"sv, R"({"selector":"a","ref":"e1"})"sv, R"({"ref":"one"})"sv,
             R"({"limit":0})"sv, R"({"limit":-1})"sv, R"({"limit":1.5})"sv, R"({"limit":"9"})"sv, R"({"offset":-1})"sv,
             R"({"offset":0.5})"sv, R"({"offset":null})"sv, R"({"offset":18446744073709551616})"sv, R"({"timeout":"soon"})"sv })
        EXPECT(element_request_of("request_snapshot"sv, message).is_error());
}

static OutlineAnswer outline_answer(StringView json)
{
    return MUST(parse_outline_answer(MUST(JsonValue::from_string(json)).as_object()));
}

static OutlinePart::Frame outline_frame(StringView navigable, size_t line, size_t depth, Optional<size_t> part)
{
    return { hint_navigable_from_name(navigable).value(), line, depth, part };
}

TEST_CASE(outline_answers_are_checked)
{
    EXPECT(parse_outline_answer(JsonObject {}).is_error());
    for (auto json : { R"({"text":"a"})"sv, R"({"next_ref":1})"sv, R"({"text":7,"next_ref":1})"sv, R"({"text":"a","next_ref":"1"})"sv })
        EXPECT(parse_outline_answer(MUST(JsonValue::from_string(json)).as_object()).is_error());

    auto empty = outline_answer(R"({"text":"","next_ref":4,"frames":[{"navigable":"3:4","line":0,"depth":1}]})"sv);
    EXPECT(empty.part.text.is_empty());
    EXPECT(empty.part.frames.is_empty());
    EXPECT_EQ(empty.next_ref, 4u);
    EXPECT(outline_answer(R"({"text":"a","next_ref":1,"frames":7})"sv).part.frames.is_empty());

    // A frame names a navigable, a line of the text and how far in what is below that line is, and comes after the
    // frame before it.
    auto answer = outline_answer(R"~({"text":"a\n  iframe\nb","next_ref":9,"frames":[
        {"navigable":"3:4","line":1,"depth":2},
        {"navigable":"3:5","line":3,"depth":1},
        {"navigable":"bad","line":0,"depth":1},
        {"navigable":"3:6","line":0},
        {"navigable":"3:7","depth":1},
        {"navigable":"3:8","line":0,"depth":4097},
        {"navigable":"3:9","line":-1,"depth":1},
        {"line":0,"depth":1},
        7,
        {"navigable":"3:10","line":2,"depth":0},
        {"navigable":"3:11","line":2,"depth":1},
        {"navigable":"3:12","line":0,"depth":1}
    ]})~"sv);
    EXPECT_EQ(answer.part.text, "a\n  iframe\nb"_string);
    EXPECT_EQ(answer.next_ref, 9u);
    VERIFY(answer.part.frames.size() == 2);
    EXPECT_EQ(answer.part.frames[0].navigable.namespace_id, 3u);
    EXPECT_EQ(answer.part.frames[0].navigable.local_id, 4u);
    EXPECT_EQ(answer.part.frames[0].line, 1u);
    EXPECT_EQ(answer.part.frames[0].depth, 2u);
    EXPECT(!answer.part.frames[0].part.has_value());
    EXPECT_EQ(answer.part.frames[1].navigable.local_id, 10u);
    EXPECT_EQ(answer.part.frames[1].line, 2u);
    EXPECT_EQ(answer.part.frames[1].depth, 0u);

    // One part has no more frames than maximum_outline_frames.
    StringBuilder many;
    many.append(R"({"next_ref":1,"text":"a)"sv);
    for (size_t i = 0; i < maximum_outline_frames + 5; ++i)
        many.append("\\na"sv);
    many.append(R"(","frames":[)"sv);
    for (size_t i = 0; i < maximum_outline_frames + 5; ++i)
        many.appendff("{}{{\"navigable\":\"1:{}\",\"line\":{},\"depth\":1}}", i == 0 ? ""sv : ","sv, i, i);
    many.append("]}"sv);
    EXPECT_EQ(outline_answer(many.string_view()).part.frames.size(), maximum_outline_frames);
}

TEST_CASE(outlines_have_the_part_of_a_frame_below_its_line)
{
    EXPECT_EQ(assemble_outline({}), ""_string);

    Vector<OutlinePart> parts;
    parts.append({ "a\n  iframe ref=e2\nb\niframe ref=e3"_string, { outline_frame("1:2"sv, 1, 2, 1), outline_frame("1:3"sv, 3, 1, 2) } });
    parts.append({ "c\n  iframe ref=e5"_string, { outline_frame("1:4"sv, 1, 2, 3) } });
    parts.append({ "d\n  e"_string, {} });
    parts.append({ "f"_string, {} });
    EXPECT_EQ(assemble_outline(parts), "a\n  iframe ref=e2\n    c\n      iframe ref=e5\n        f\nb\niframe ref=e3\n  d\n    e"_string);

    // A frame has nothing below it without a part, with an empty one, and with one that is not after its own.
    Vector<OutlinePart> without;
    without.append({ "iframe ref=e1\niframe ref=e2\niframe ref=e3\niframe ref=e4"_string, { outline_frame("1:2"sv, 0, 1, {}), outline_frame("1:3"sv, 1, 1, 1), outline_frame("1:4"sv, 2, 1, 0), outline_frame("1:5"sv, 3, 1, 7) } });
    without.append({ String {}, {} });
    EXPECT_EQ(assemble_outline(without), without[0].text);

    Vector<OutlinePart> empty;
    empty.append({ String {}, {} });
    EXPECT_EQ(assemble_outline(empty), ""_string);
}

TEST_CASE(pieces_of_an_outline_end_with_a_line)
{
    auto outline = "one\ntwo\nthree"sv;
    auto whole = piece_of_outline(outline, 0, outline.length());
    EXPECT_EQ(whole.text, outline);
    EXPECT(!whole.next.has_value());

    for (u64 limit : { 7, 8, 12 }) {
        auto piece = piece_of_outline(outline, 0, limit);
        EXPECT_EQ(piece.text, "one\ntwo"sv);
        EXPECT_EQ(piece.next, Optional<u64> { 8 });
    }
    auto first = piece_of_outline(outline, 0, 5);
    EXPECT_EQ(first.text, "one"sv);
    EXPECT_EQ(first.next, Optional<u64> { 4 });
    auto rest = piece_of_outline(outline, 8, 100);
    EXPECT_EQ(rest.text, "three"sv);
    EXPECT(!rest.next.has_value());
    auto beyond = piece_of_outline(outline, 99, 5);
    EXPECT(beyond.text.is_empty());
    EXPECT(!beyond.next.has_value());

    // A line that is longer than the limit is cut between two characters, and no character is.
    auto line = "gr\xc3\xb6\xc3\x9f"
                "er"sv;
    auto cut = piece_of_outline(line, 0, 3);
    EXPECT_EQ(cut.text, "gr"sv);
    EXPECT_EQ(cut.next, Optional<u64> { 2 });
    auto character = piece_of_outline(line, 2, 1);
    EXPECT_EQ(character.text, "\xc3\xb6"sv);
    EXPECT_EQ(character.next, Optional<u64> { 4 });
    // An offset in a character is that of the next one.
    auto inside = piece_of_outline(line, 3, 100);
    EXPECT_EQ(inside.text, "\xc3\x9f"
                           "er"sv);
    EXPECT(!inside.next.has_value());
}

TEST_CASE(evals_with_args_call_the_source)
{
    EXPECT_EQ(MUST(eval_of(R"({"source":"f","args":[]})"sv)).source, "(f\n)()"_string);
    EXPECT_EQ(MUST(eval_of(R"({"source":"(a) => a // the first","args":["q\"'\n</script>",[1,{"b":null}],true]})"sv)).source,
        "((a) => a // the first\n)(\"q\\\"'\\n</script>\",[1,{\"b\":null}],true)"_string);
}

TEST_CASE(eval_values_keep_their_json)
{
    for (auto json : { "null"sv, "true"sv, "\"a\\nb\""sv, "0.30000000000000004"sv, "-12"sv, "9007199254740991"sv,
             "[1,[],{}]"sv, "{\"b\":1,\"a\":{\"c\":[null]}}"sv, "\"\\\\ud800\""sv }) {
        auto value = eval_value_from_json(json);
        VERIFY(!value.is_error());
        EXPECT_EQ(value.value().serialized(), json);
    }
    EXPECT(eval_value_from_json(""sv).is_error());
    EXPECT(eval_value_from_json("{"sv).is_error());
    EXPECT(eval_value_from_json("1}"sv).is_error());
    EXPECT(eval_value_from_json("\"\\"sv).is_error());
    EXPECT(eval_value_from_json("\"\\u12"sv).is_error());
    EXPECT(eval_value_from_json("\"\xed\xa0\x80\""sv).is_error());

    auto deep = ByteString::formatted("{}{}", ByteString::repeated('[', 100'000), ByteString::repeated(']', 100'000));
    EXPECT(eval_value_from_json(deep).is_error());
    auto long_string = ByteString::formatted("\"{}\"", ByteString::repeated('a', maximum_eval_value_bytes));
    EXPECT(eval_value_from_json(long_string).is_error());
}

TEST_CASE(eval_values_have_no_lone_surrogates)
{
    auto string_of = [](StringView json) { return MUST(eval_value_from_json(json)).as_string(); };
    EXPECT_EQ(string_of("\"a\\ud800b\""sv), "a\uFFFDb"_string);
    EXPECT_EQ(string_of("\"\\udc00\""sv), "\uFFFD"_string);
    EXPECT_EQ(string_of("\"\\ud800\\ud800\\udc00\""sv), "\uFFFD\U00010000"_string);
    EXPECT_EQ(string_of("\"\\ud83d\\ude00\""sv), "\U0001F600"_string);
    EXPECT_EQ(string_of("\"\\u00e9\\u0041\""sv), "éA"_string);
    auto object = MUST(eval_value_from_json("{\"\\ud800\":1}"sv));
    EXPECT_EQ(object.as_object().get_integer<int>("\uFFFD"sv), 1);
}
