// AeroX account gate. Two modes:
//   aerox_auth_dialog key [--error TEXT]
//   aerox_auth_dialog cookie [--error TEXT]
// On submit the chosen value is written to stdout as a single line
// "KEY=<value>" / "COOKIE=<value>" and the process exits 0. Closing the
// window exits 1. The value is never logged or stored by this helper.
#include <adwaita.h>
#include <gtk/gtk.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

constexpr char kKeyPrefix[] = "KEY=";
constexpr char kCookiePrefix[] = "COOKIE=";

constexpr char kStyle[] = R"css(
window.aerox-auth {
  background-color: #14161c;
  color: #f2f3f7;
}
.aerox-card {
  padding: 36px 40px 32px 40px;
  border-spacing: 22px;
}
.aerox-brand {
  color: #8fb8ff;
  font-size: 13px;
  font-weight: 800;
  letter-spacing: 3px;
}
.aerox-title {
  color: #ffffff;
  font-size: 26px;
  font-weight: 800;
}
.aerox-subtitle {
  color: rgba(242, 243, 247, 0.72);
  font-size: 14px;
}
.aerox-entry {
  min-height: 44px;
  padding: 4px 12px;
  border-radius: 12px;
  background: #1e2129;
  color: #f2f3f7;
  box-shadow: inset 0 0 0 1px rgba(143, 184, 255, 0.22);
}
.aerox-entry:focus-within {
  box-shadow: inset 0 0 0 2px #8fb8ff;
}
.aerox-entry.mono {
  font-family: monospace;
  font-size: 12px;
}
.aerox-error {
  color: #ff8f8f;
  font-size: 13px;
}
.aerox-submit {
  min-height: 40px;
  padding: 6px 22px;
  border-radius: 12px;
  background: #2f6bff;
  color: #ffffff;
  font-weight: 700;
}
.aerox-submit:hover {
  background: #3f79ff;
}
.aerox-submit:active {
  background: #2a5fe0;
}
)css";

enum class Mode { kKey, kCookie };

struct State {
  GtkWidget* window = nullptr;
  GtkWidget* entry = nullptr;
  GtkWidget* error = nullptr;
  Mode mode = Mode::kKey;
  GMainLoop* loop = nullptr;
  bool submitted = false;
};

Mode ParseMode(const char* argument) {
  return (argument != nullptr && std::strcmp(argument, "cookie") == 0)
             ? Mode::kCookie
             : Mode::kKey;
}

std::string Trim(std::string value) {
  const char* kWhitespace = " \t\r\n";
  const std::size_t begin = value.find_first_not_of(kWhitespace);
  if (begin == std::string::npos) return {};
  const std::size_t end = value.find_last_not_of(kWhitespace);
  return value.substr(begin, end - begin + 1);
}

void ShowError(State* state, const char* message) {
  if (state->error == nullptr) return;
  gtk_label_set_text(GTK_LABEL(state->error), message);
  gtk_widget_set_visible(state->error, TRUE);
}

void Submit(State* state) {
  const char* raw = gtk_editable_get_text(GTK_EDITABLE(state->entry));
  const std::string value = Trim(raw != nullptr ? raw : "");
  if (value.empty()) {
    ShowError(state, state->mode == Mode::kKey
                         ? "Enter your license key."
                         : "Paste a .ROBLOSECURITY cookie value.");
    return;
  }
  const char* prefix =
      state->mode == Mode::kKey ? kKeyPrefix : kCookiePrefix;
  std::fputs(prefix, stdout);
  std::fputs(value.c_str(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
  state->submitted = true;
  g_main_loop_quit(state->loop);
}

void OnSubmitClicked(GtkButton*, gpointer user_data) {
  Submit(static_cast<State*>(user_data));
}

void OnEntryActivate(GtkEntry*, gpointer user_data) {
  Submit(static_cast<State*>(user_data));
}

gboolean OnWindowClose(GtkWindow*, gpointer user_data) {
  g_main_loop_quit(static_cast<State*>(user_data)->loop);
  return FALSE;
}

bool InstallStyle() {
  g_set_application_name("AeroX");
  if (!gtk_init_check()) return false;
  GtkSettings* settings = gtk_settings_get_default();
  if (settings != nullptr) {
    g_object_set(settings, "gtk-application-prefer-dark-theme", FALSE, nullptr);
  }
  adw_init();
  GdkDisplay* display = gdk_display_get_default();
  if (display == nullptr) return false;
  adw_style_manager_set_color_scheme(adw_style_manager_get_default(),
                                     ADW_COLOR_SCHEME_FORCE_DARK);
  adw_style_manager_set_color_scheme(
      adw_style_manager_get_for_display(display), ADW_COLOR_SCHEME_FORCE_DARK);
  GtkCssProvider* provider = gtk_css_provider_new();
  gtk_css_provider_load_from_string(provider, kStyle);
  gtk_style_context_add_provider_for_display(
      display, GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_USER);
  g_object_unref(provider);
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  const Mode mode = ParseMode(argc > 1 ? argv[1] : nullptr);
  const char* initial_error = nullptr;
  for (int index = 2; index + 1 < argc; ++index) {
    if (std::strcmp(argv[index], "--error") == 0) {
      initial_error = argv[index + 1];
      break;
    }
  }
  if (!InstallStyle()) {
    std::fprintf(stderr, "aerox_auth_dialog: no display available\n");
    return EXIT_FAILURE;
  }

  State state;
  state.mode = mode;
  state.loop = g_main_loop_new(nullptr, FALSE);

  GtkWidget* window_widget = adw_window_new();
  state.window = window_widget;
  gtk_widget_add_css_class(window_widget, "aerox-auth");
  gtk_window_set_title(GTK_WINDOW(window_widget),
                       mode == Mode::kKey ? "AeroX" : "AeroX sign in");
  gtk_window_set_default_size(GTK_WINDOW(window_widget), 520, 300);
  gtk_window_set_resizable(GTK_WINDOW(window_widget), FALSE);

  GtkWidget* view = adw_toolbar_view_new();
  GtkWidget* header = adw_header_bar_new();
  adw_header_bar_set_show_title(ADW_HEADER_BAR(header), FALSE);
  adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);

  GtkWidget* card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
  gtk_widget_add_css_class(card, "aerox-card");

  GtkWidget* brand = gtk_label_new("AEROX");
  gtk_widget_add_css_class(brand, "aerox-brand");
  gtk_widget_set_halign(brand, GTK_ALIGN_START);
  gtk_box_append(GTK_BOX(card), brand);

  GtkWidget* title = gtk_label_new(
      mode == Mode::kKey ? "License key" : "Roblox cookie");
  gtk_widget_add_css_class(title, "aerox-title");
  gtk_widget_set_halign(title, GTK_ALIGN_START);
  gtk_box_append(GTK_BOX(card), title);

  GtkWidget* subtitle = gtk_label_new(
      mode == Mode::kKey
          ? "Paste the key from your AeroX subscription."
          : "Paste the .ROBLOSECURITY value from roblox.com. It stays on this "
            "machine and is never uploaded to AeroX servers.");
  gtk_widget_add_css_class(subtitle, "aerox-subtitle");
  gtk_label_set_wrap(GTK_LABEL(subtitle), TRUE);
  gtk_widget_set_halign(subtitle, GTK_ALIGN_START);
  gtk_box_append(GTK_BOX(card), subtitle);

  GtkWidget* entry = gtk_entry_new();
  state.entry = entry;
  gtk_widget_add_css_class(entry, "aerox-entry");
  if (mode == Mode::kCookie) {
    gtk_widget_add_css_class(entry, "mono");
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "_|WARNING:-DO-NOT-SHARE...");
  } else {
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "AEROX-XXXX-XXXX-XXXX");
  }
  gtk_widget_set_hexpand(entry, TRUE);
  g_signal_connect(entry, "activate", G_CALLBACK(OnEntryActivate), &state);
  gtk_box_append(GTK_BOX(card), entry);

  GtkWidget* error = gtk_label_new("");
  state.error = error;
  gtk_widget_add_css_class(error, "aerox-error");
  gtk_label_set_wrap(GTK_LABEL(error), TRUE);
  gtk_widget_set_halign(error, GTK_ALIGN_START);
  gtk_widget_set_visible(error, initial_error != nullptr);
  if (initial_error != nullptr) {
    gtk_label_set_text(GTK_LABEL(error), initial_error);
  }
  gtk_box_append(GTK_BOX(card), error);

  GtkWidget* submit = gtk_button_new_with_label("Continue");
  gtk_widget_add_css_class(submit, "aerox-submit");
  gtk_widget_set_halign(submit, GTK_ALIGN_END);
  g_signal_connect(submit, "clicked", G_CALLBACK(OnSubmitClicked), &state);
  gtk_box_append(GTK_BOX(card), submit);

  adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), card);
  adw_window_set_content(ADW_WINDOW(window_widget), view);
  g_signal_connect(window_widget, "close-request", G_CALLBACK(OnWindowClose),
                   &state);
  gtk_window_present(GTK_WINDOW(window_widget));
  gtk_widget_grab_focus(entry);

  g_main_loop_run(state.loop);
  g_main_loop_unref(state.loop);
  return state.submitted ? EXIT_SUCCESS : EXIT_FAILURE;
}
