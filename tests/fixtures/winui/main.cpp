#include <sentry.h>
#undef GetCurrentTime

#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>

#include <cstdio>
#include <cstring>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;

static int g_argc = 0;
static char **g_argv = nullptr;

static bool
has_arg(const char *arg)
{
    for (int i = 1; i < g_argc; i++) {
        if (strcmp(g_argv[i], arg) == 0) {
            return true;
        }
    }
    return false;
}

static void
configure_initial_scope(sentry_scope_t *scope, void *)
{
    sentry_scope_set_tag(scope, "test.initial-tag", "initial-value");

    sentry_value_t context = sentry_value_new_object();
    sentry_value_set_by_key(context, "foo", sentry_value_new_string("bar"));
    sentry_scope_set_context(scope, "initial", context);
}

static void
stow()
{
    throw hresult_error(E_FAIL);
}

// Unhandled exceptions in XAML event handlers and DispatcherQueue callbacks
// become stowed exceptions (STATUS_STOWED_EXCEPTION).
static void
on_loaded(Controls::Panel const &panel, void (*action)())
{
    Controls::TextBlock block;
    block.Loaded([action](auto &&, auto &&) { action(); });
    panel.Children().Append(block);
}

static void
on_dispatcher(Controls::Panel const &, void (*action)())
{
    winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread()
        .TryEnqueue([action] { action(); });
}

static void
add_button(Controls::Panel const &panel, const wchar_t *label,
    const wchar_t *arg,
    void (*context)(Controls::Panel const &, void (*)()), void (*action)())
{
    Controls::Button button;
    button.Content(box_value(label));
    Controls::ToolTipService::SetToolTip(button, box_value(arg));
    button.HorizontalAlignment(HorizontalAlignment::Stretch);
    button.Click([panel, context, action](
                     auto &&, auto &&) { context(panel, action); });
    panel.Children().Append(button);
}

struct App : ApplicationT<App> {
    void
    OnLaunched(LaunchActivatedEventArgs const &)
    {
        Controls::StackPanel content;
        content.Spacing(8);
        content.HorizontalAlignment(HorizontalAlignment::Center);
        content.VerticalAlignment(VerticalAlignment::Center);
        add_button(content, L"Dispatcher: access violation",
            L"dispatcher-crash", on_dispatcher, sentry_crash);
        add_button(content, L"Dispatcher: stowed exception",
            L"dispatcher-exception", on_dispatcher, stow);
        add_button(content, L"Loaded: access violation", L"loaded-crash",
            on_loaded, sentry_crash);
        add_button(content, L"Loaded: stowed exception", L"loaded-exception",
            on_loaded, stow);

        // command-line scenarios used by tests/test_integration_wer.py
        if (has_arg("loaded-crash")) {
            on_loaded(content, sentry_crash);
        } else if (has_arg("loaded-exception")) {
            on_loaded(content, stow);
        } else if (has_arg("dispatcher-crash")) {
            on_dispatcher(content, sentry_crash);
        } else if (has_arg("dispatcher-exception")) {
            on_dispatcher(content, stow);
        }

        m_window = Window();
        m_window.Title(L"sentry_test_winui");
        m_window.Content(content);
        m_window.AppWindow().Resize({ 400, 300 });
        m_window.Activate();
    }

    Window m_window { nullptr };
};

int
main(int argc, char **argv)
{
    g_argc = argc;
    g_argv = argv;

    sentry_options_t *options = sentry_options_new();
#ifdef SENTRY_TEST_DSN
    sentry_options_set_dsn(options, SENTRY_TEST_DSN);
#endif
    sentry_options_set_database_path(options, ".sentry-native");
    sentry_options_set_auto_session_tracking(options, false);
    sentry_options_set_environment(options, "development");
    sentry_options_set_release(options, "test-example-release");
    sentry_options_set_debug(options, 1);
    if (has_arg("initial-scope")) {
        sentry_options_set_initial_scope(
            options, configure_initial_scope, nullptr);
    }

    char e2e_test_id[37] = { 0 };
    if (has_arg("e2e-test")) {
        sentry_uuid_t test_uuid = sentry_uuid_new_v4();
        sentry_uuid_as_string(&test_uuid, e2e_test_id);
    }

    if (sentry_init(options) != 0) {
        return EXIT_FAILURE;
    }

    if (e2e_test_id[0] != '\0') {
        sentry_set_tag("test.id", e2e_test_id);
        sentry_set_tag("test.suite", "e2e");
        printf("TEST_ID:%s\n", e2e_test_id);
        fflush(stdout);
    }

    sentry_set_transaction("test-transaction");
    sentry_set_extra("extra stuff", sentry_value_new_string("some value"));
    sentry_set_extra("…unicode key…",
        // https://xkcd.com/1813/ :-)
        sentry_value_new_string("őá…–🤮🚀¿ 한글 테스트"));
    sentry_set_tag("expected-tag", "some value");
    sentry_set_tag("not-expected-tag", "some value");
    sentry_remove_tag("not-expected-tag");

    sentry_value_t context = sentry_value_new_object();
    sentry_value_set_by_key(
        context, "type", sentry_value_new_string("runtime"));
    sentry_value_set_by_key(
        context, "name", sentry_value_new_string("testing-runtime"));
    sentry_set_context("runtime", context);

    sentry_set_user(sentry_value_new_user(NULL, "some_name", NULL, NULL));

    init_apartment(apartment_type::single_threaded);
    Application::Start([](auto &&) { make<App>(); });

    sentry_close();
    return 0;
}
