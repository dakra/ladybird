/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/HashMap.h>
#include <AK/NeverDestroyed.h>
#include <AK/Utf16String.h>
#include <LibGC/Function.h>
#include <LibGC/Heap.h>
#include <LibGC/Weak.h>
#include <LibWeb/DOM/Document.h>
#include <LibWeb/HTML/EventLoop/EventLoop.h>
#include <LibWeb/HTML/Scripting/ClassicScript.h>
#include <LibWeb/HTML/Scripting/Environments.h>
#include <LibWeb/Page/ScriptEvaluation.h>

extern "C" {
// Defined in Bindings/Rust/src/html/running_scripts.rs.
void web_html_run_a_classic_script_for_settled_json_result(Web::HTML::ClassicScript&, bool wants_result, bool detailed_errors, bool printed, u64 context, void (*on_settled)(u64 context, bool threw, FlatPtr string));
}

namespace Web {

struct PendingEvaluation {
    GC::Weak<DOM::Document> document;
    Function<void(bool threw, String json_or_message)> callback;
};

// The evaluations whose result has not settled, by serial. One whose document is gone stays until the next evaluation,
// so that a promise that never settles keeps nothing alive for long.
static HashMap<u64, PendingEvaluation>& pending_evaluations()
{
    static NeverDestroyed<HashMap<u64, PendingEvaluation>> evaluations;
    return *evaluations;
}

void evaluate_script(DOM::Document& document, String const& source, bool print, Function<void(bool threw, String json_or_message)> callback)
{
    static u64 next_serial = 1;
    auto serial = next_serial++;
    pending_evaluations().remove_all_matching([](auto const&, auto const& evaluation) {
        return !evaluation.document || !evaluation.document->is_fully_active();
    });
    pending_evaluations().set(serial, { document, move(callback) });

    // NB: A task does not run while a script waits in a dialog it opened.
    HTML::queue_global_task(HTML::Task::Source::Unspecified, document.relevant_settings_object(), GC::create_function(GC::Heap::the(), GC::captures(GC::Ref { document }, serial, source, print), [](auto& document, auto serial, auto& source, auto print) {
        auto& settings = document->relevant_settings_object();
        if (HTML::is_scripting_disabled(settings)) {
            if (auto evaluation = pending_evaluations().take(serial); evaluation.has_value())
                evaluation->callback(true, "the document may not run scripts"_string);
            return;
        }
        auto script = HTML::ClassicScript::create("(eval)", Utf16String::from_utf8(source), settings, settings.api_base_url());
        web_html_run_a_classic_script_for_settled_json_result(*script, true, true, print, serial, [](u64 serial, bool threw, FlatPtr string) {
            auto json_or_message = MUST(String::from_utf16_with_replacement_character(Utf16String::adopt_raw(string)));
            if (auto evaluation = pending_evaluations().take(serial); evaluation.has_value())
                evaluation->callback(threw, move(json_or_message));
        });
    }));
}

}
