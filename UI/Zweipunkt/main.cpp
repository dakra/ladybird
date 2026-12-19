/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/LexicalPath.h>
#include <AK/Vector.h>
#include <LibCore/System.h>
#include <LibFileSystem/FileSystem.h>
#include <LibMain/Main.h>
#include <LibWebCommon/WebView/Utilities.h>
#include <LibWebView/ZweipunktVersion.h>

#include <errno.h>
#include <unistd.h>

static char server_mode[] = "--headless=server";

// zweipunkt is the Hub in its server mode, which takes over this process.
ErrorOr<int> ladybird_main(Main::Arguments arguments)
{
    Vector<char*> hub_arguments;
    hub_arguments.append(arguments.argv[0]);
    hub_arguments.append(server_mode);

    auto is_option = true;
    for (int i = 1; i < arguments.argc; ++i) {
        auto argument = arguments.strings[i];
        if (argument == "--"sv)
            is_option = false;
        if (is_option && argument == "--version"sv) {
            outln("{}", WebView::zweipunkt_version_string());
            return 0;
        }
        if (is_option && argument == StringView { server_mode, sizeof(server_mode) - 1 })
            continue;
        if (is_option && (argument == "--headless"sv || argument.starts_with("--headless="sv)))
            return Error::from_string_literal("zweipunkt has no headless mode but server");
        hub_arguments.append(arguments.argv[i]);
    }
    hub_arguments.append(nullptr);

    // NB: On macOS the path of a program that was started through a link is that of the link, which has no Hub beside it.
    auto program_path = TRY(FileSystem::real_path(TRY(Core::System::current_executable_path())));
    WebView::platform_init(LexicalPath::dirname(program_path));

    for (auto const& path : TRY(WebView::get_paths_for_helper_process("ladybird-hub"sv))) {
        if (Core::System::access(path, X_OK).is_error())
            continue;
        ::execv(path.characters(), hub_arguments.data());
        return Error::from_syscall("execv"sv, errno);
    }
    return Error::from_string_literal("Unable to find the program ladybird-hub, which zweipunkt runs");
}
