// Exercise the production entry point and private handlers without adding a
// testing protocol or bypass to the installed compositor. Link wrappers observe
// its server through the registered backend listener and add fixture-only I/O.
#define main greeter_compositor_main
#include "compositor/noctalia_compositor.c"
#undef main

#include <fcntl.h>
#include <sys/socket.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/multi.h>
#include <wlr/interfaces/wlr_pointer.h>
#include <wlr/interfaces/wlr_touch.h>

static struct greeter_server* test_server;
static struct wlr_backend* headless;
static int control[2];
static bool failed;
static bool completed;
static struct wlr_surface* saved_focus;
static unsigned scene_commits, requested_vt;
static bool fail_scene_commit;
static struct wlr_output *fail_enable, *fail_disable;
static unsigned enable_attempts;

bool __real_wlr_output_commit_state(struct wlr_output*, const struct wlr_output_state*);
bool __wrap_wlr_output_commit_state(struct wlr_output* output, const struct wlr_output_state* state) {
  if (output == fail_enable && (state->committed & WLR_OUTPUT_STATE_ENABLED) && state->enabled) {
    ++enable_attempts;
    return false;
  }
  if (output == fail_disable && (state->committed & WLR_OUTPUT_STATE_ENABLED) && !state->enabled)
    return false;
  return __real_wlr_output_commit_state(output, state);
}

bool __wrap_wlr_session_change_vt(struct wlr_session* session, unsigned vt) {
  (void)session;
  requested_vt = vt;
  return true;
}
static struct wlr_keyboard* fixture_keyboard;
static struct wlr_touch* fixture_touch;
static struct wlr_pointer* fixture_pointer;
static bool check(bool condition, const char* message);

bool __real_wlr_scene_output_commit(struct wlr_scene_output*, const struct wlr_scene_output_state_options*);
bool __wrap_wlr_scene_output_commit(
    struct wlr_scene_output* output, const struct wlr_scene_output_state_options* options
) {
  ++scene_commits;
  return !fail_scene_commit && __real_wlr_scene_output_commit(output, options);
}

static bool check_frame_retention(void) {
  struct greeter_output* first = wl_container_of(test_server->outputs.next, first, link);
  struct greeter_output* second = wl_container_of(first->link.next, second, link);
  if (!check(
          first->view != NULL && second->view != NULL && first->view->mapped && second->view->mapped,
          "missing views for frame retention"
      )) {
    return false;
  }
  const unsigned before = scene_commits;
  first->view->mapped = false;
  second->view->mapped = false;
  handle_output_frame(&first->frame, NULL);
  const bool retained = scene_commits == before;
  first->view->mapped = true;
  second->view->mapped = true;
  handle_output_frame(&first->frame, NULL);
  return check(retained && scene_commits == before + 1, "last frame was lost or a remapped view did not repaint");
}

static bool check(bool condition, const char* message) {
  if (!condition) {
    fprintf(stderr, "compositor lifecycle: %s\n", message);
    failed = true;
  }
  return condition;
}

static void find_headless(struct wlr_backend* backend, void* data) {
  (void)data;
  if (wlr_backend_is_headless(backend)) {
    headless = backend;
  }
}

bool __real_wlr_backend_start(struct wlr_backend* backend);
bool __wrap_wlr_backend_start(struct wlr_backend* backend) {
  struct wl_listener* listener;
  wl_list_for_each(listener, &backend->events.new_output.listener_list, link) {
    if (listener->notify == handle_new_output) {
      test_server = wl_container_of(listener, test_server, new_output);
      break;
    }
  }
  wlr_multi_for_each_backend(backend, find_headless, NULL);
  return __real_wlr_backend_start(backend);
}

static bool check_views(int count) {
  int outputs = 0;
  int mapped = 0;
  struct greeter_output* output;
  wl_list_for_each(output, &test_server->outputs, link) {
    outputs++;
    if (output->view != NULL) {
      pid_t pid = 0;
      wl_client_get_credentials(output->view->toplevel->base->client->client, &pid, NULL, NULL);
      if (!check(pid == test_server->child_pid, "foreign process owns an output")) {
        return false;
      }
      mapped += output->view->mapped;
    }
  }
  return check(outputs == count && mapped == count, "wrong output/mapped-view count");
}

static bool check_idle_wake(void) {
  test_server->last_activity = (struct timespec){0};
  test_server->screens_blanked = true;
  struct wlr_keyboard keyboard;
  static const struct wlr_keyboard_impl impl = {.name = "wake-test"};
  wlr_keyboard_init(&keyboard, &impl, "wake-test");
  mark_blanked(test_server);
  handle_new_input(&test_server->new_input, &keyboard.base);
  const bool ignored = test_server->last_activity.tv_sec == 0;
  wlr_keyboard_finish(&keyboard);
  test_server->blanked_at.tv_sec -= 2;
  wlr_keyboard_init(&keyboard, &impl, "wake-test");
  handle_new_input(&test_server->new_input, &keyboard.base);
  const bool keyboard_woke = test_server->last_activity.tv_sec != 0;
  wlr_keyboard_finish(&keyboard);

  test_server->last_activity = (struct timespec){0};
  mark_blanked(test_server);
  struct greeter_switch lid = {.server = test_server, .lid_closed = true};
  struct wlr_switch_toggle_event opened = {.switch_type = WLR_SWITCH_TYPE_LID, .switch_state = WLR_SWITCH_STATE_OFF};
  handle_switch_toggle(&lid.toggle, &opened);
  const bool lid_woke = !lid.lid_closed && test_server->last_activity.tv_sec != 0;
  test_server->screens_blanked = false;
  return check(ignored && keyboard_woke && lid_woke, "hotplug holdoff or lid wake did not behave as expected");
}

static bool check_wake_press(void) {
  bool swallowed = false;
  mark_blanked(test_server);
  const bool press = wake_press(test_server, &swallowed, true);
  const bool repeat = wake_press(test_server, &swallowed, true);
  const bool release = wake_press(test_server, &swallowed, false);
  const bool settled = monotonic_ms() < test_server->wake_until_ms;
  test_server->wake_until_ms = 0;
  const bool next = wake_press(test_server, &swallowed, true);
  mark_blanked(test_server);
  struct wlr_touch_down_event down = {.touch_id = 42};
  struct wlr_touch_up_event up = {.touch_id = 42};
  handle_cursor_touch_down(&test_server->cursor_touch_down, &down);
  handle_cursor_touch_up(&test_server->cursor_touch_up, &up);
  test_server->screens_blanked = false;
  return check(
      press && repeat && release && settled && !next && !touch_point_for_id(test_server, 42),
      "wake sequence leaked input"
  );
}

static bool check_missing_frame(void) {
  struct greeter_output* output = wl_container_of(test_server->outputs.next, output, link);
  mark_blanked(test_server);
  note_pointer_activity(test_server);
  const int64_t bound = test_server->wake_until_ms;
  fail_scene_commit = true;
  handle_output_frame(&output->frame, NULL);
  fail_scene_commit = false;
  if (!check(
          test_server->awaiting_wake_frame && bound > monotonic_ms() && bound == test_server->wake_until_ms,
          "failed commit ended the wake guard"
      ))
    return false;
  test_server->wake_until_ms = monotonic_ms() - 1;
  return check(!wake_press(test_server, NULL, true), "missing first frame blocked input past the wake bound");
}

static bool check_vt_wake(void) {
  struct wlr_session session = {.active = true};
  test_server->session = &session;
  struct xkb_state* xkb = fixture_keyboard->xkb_state;
  xkb_state_update_key(xkb, KEY_LEFTCTRL + 8, XKB_KEY_DOWN);
  xkb_state_update_key(xkb, KEY_LEFTALT + 8, XKB_KEY_DOWN);
  mark_blanked(test_server);
  struct wlr_keyboard_key_event key = {.keycode = KEY_F2, .state = WL_KEYBOARD_KEY_STATE_PRESSED};
  wl_signal_emit_mutable(&fixture_keyboard->events.key, &key);
  key.state = WL_KEYBOARD_KEY_STATE_RELEASED;
  wl_signal_emit_mutable(&fixture_keyboard->events.key, &key);
  xkb_state_update_key(xkb, KEY_LEFTALT + 8, XKB_KEY_UP);
  xkb_state_update_key(xkb, KEY_LEFTCTRL + 8, XKB_KEY_UP);
  test_server->session = NULL;
  return check(requested_vt == 2, "wake input swallowed the VT switch");
}

static bool check_pointer_removal(void) {
  struct wlr_pointer removed;
  static const struct wlr_pointer_impl impl = {.name = "removed-wake-pointer"};
  wlr_pointer_init(&removed, &impl, "removed-wake-pointer");
  handle_new_input(&test_server->new_input, &removed.base);
  mark_blanked(test_server);
  struct wlr_pointer_button_event press = {
      .pointer = &removed,
      .button = BTN_LEFT,
      .state = WL_POINTER_BUTTON_STATE_PRESSED,
  };
  handle_cursor_button(&test_server->cursor_button, &press);
  wlr_pointer_finish(&removed);
  struct greeter_pointer* remaining = wl_container_of(test_server->pointers.next, remaining, link);
  return check(
      wl_list_length(&test_server->pointers) == 1
          && remaining->device == &fixture_pointer->base
          && !remaining->wake_buttons[BTN_LEFT],
      "removed pointer left swallowed state on a different device"
  );
}

static bool check_focus(void) {
  struct wlr_surface* focus = test_server->seat->keyboard_state.focused_surface;
  pid_t pid = 0;
  if (!check(focus != NULL, "remaining greeter has no keyboard focus")) {
    return false;
  }
  wl_client_get_credentials(wl_resource_get_client(focus->resource), &pid, NULL, NULL);
  return check(pid == test_server->child_pid, "keyboard focus belongs to foreign process");
}

static bool send_power_input(char command) {
  if (command == 'k') {
    if (!check_focus())
      return false;
    struct wlr_keyboard_key_event key = {.keycode = KEY_ENTER, .state = WL_KEYBOARD_KEY_STATE_PRESSED};
    wl_signal_emit_mutable(&fixture_keyboard->events.key, &key);
    key.state = WL_KEYBOARD_KEY_STATE_RELEASED;
    wl_signal_emit_mutable(&fixture_keyboard->events.key, &key);
    return true;
  }
  struct greeter_output* output = wl_container_of(test_server->outputs.next, output, link);
  struct wlr_box bounds;
  wlr_output_layout_get_box(test_server->output_layout, output->wlr_output, &bounds);
  const double x = bounds.x + bounds.width - 34;
  const double y = bounds.y + bounds.height - 34;
  if (command == 'p') {
    wlr_cursor_warp_closest(test_server->cursor, NULL, x, y);
    struct wlr_pointer_button_event event = {
        .pointer = fixture_pointer, .button = BTN_LEFT, .state = WL_POINTER_BUTTON_STATE_PRESSED
    };
    handle_cursor_button(&test_server->cursor_button, &event);
    event.state = WL_POINTER_BUTTON_STATE_RELEASED;
    handle_cursor_button(&test_server->cursor_button, &event);
    handle_cursor_frame(&test_server->cursor_frame, NULL);
  } else {
    struct wlr_touch_down_event down = {
        .touch = fixture_touch, .touch_id = 42, .x = (x - bounds.x) / bounds.width, .y = (y - bounds.y) / bounds.height
    };
    struct wlr_touch_up_event up = {.touch = fixture_touch, .touch_id = 42};
    handle_cursor_touch_down(&test_server->cursor_touch_down, &down);
    handle_cursor_touch_frame(&test_server->cursor_touch_frame, NULL);
    handle_cursor_touch_up(&test_server->cursor_touch_up, &up);
    handle_cursor_touch_frame(&test_server->cursor_touch_frame, NULL);
  }
  return true;
}

static int command_ready(int fd, uint32_t mask, void* data) {
  (void)mask;
  (void)data;
  char command = 0;
  bool ok = read(fd, &command, 1) == 1;
  if (ok) {
    switch (command) {
    case 'E': {
      struct greeter_output* output;
      wl_list_for_each(output, &test_server->outputs, link) {
        ok = check(output->view == NULL, "foreign toplevel consumed an empty output") && ok;
      }
      break;
    }
    case 'M':
      ok = check_views(2)
          && check_focus()
          && check_idle_wake()
          && check_wake_press()
          && check_missing_frame()
          && check_vt_wake()
          && check_pointer_removal();
      break;
    case 'V':
      ok = check_views(2) && check_focus() && check_frame_retention();
      break;
    case 'B':
      saved_focus = test_server->seat->keyboard_state.focused_surface;
      ok = check_focus();
      break;
    case 'F':
      ok = check_views(2)
          && check_focus()
          && check(test_server->seat->keyboard_state.focused_surface == saved_focus, "foreign client stole focus");
      break;
    case 'D': {
      struct greeter_output* output = output_by_identifier(test_server, "HEADLESS-1");
      ok = check(output != NULL && output->view != NULL && output->view->mapped, "missing live removal target");
      if (ok) {
        struct greeter_view* view = output->view;
        wlr_output_destroy(output->wlr_output);
        ok = check(view->output == NULL, "destroyed output left a dangling view pointer");
      }
      break;
    }
    case 'S':
      ok = check_views(1) && check_focus();
      break;
    case 'H':
      ok = check(wlr_headless_add_output(headless, 1280, 720) != NULL, "replacement output creation failed");
      break;
    case 'R': {
      struct greeter_output* panel = wl_container_of(test_server->outputs.next, panel, link);
      set_outputs_power(test_server, false);
      ok = check(!panel->wlr_output->enabled && panel->active, "fixture did not disable the existing output");
      mark_blanked(test_server);
      ok = ok
          && check(wlr_headless_add_output(headless, 1280, 720) != NULL, "replacement output creation failed")
          && check(panel->wlr_output->enabled, "replacement output left the existing panel disabled")
          && check(!test_server->screens_blanked, "replacement output left the compositor blanked");
      if (!ok)
        break;
      struct greeter_output* replacement = wl_container_of(test_server->outputs.next, replacement, link);
      struct wlr_output* unused = wlr_headless_add_output(headless, 800, 600);
      if (!check(unused != NULL, "could not create an inactive output")) {
        ok = false;
        break;
      }
      struct greeter_output* excluded = wl_container_of(test_server->outputs.next, excluded, link);
      disable_output(excluded);
      test_server->idle_timeout_sec = 1;
      test_server->last_activity.tv_sec = 0;
      fail_disable = replacement->wlr_output;
      check_idle_timeout(test_server);
      fail_disable = NULL;
      ok = check(
          panel->wlr_output->enabled
              && replacement->wlr_output->enabled
              && !test_server->screens_blanked
              && test_server->last_activity.tv_sec != 0,
          "failed disable did not roll back and restart idle timer"
      );
      set_outputs_power(test_server, false);
      mark_blanked(test_server);
      fail_enable = panel->wlr_output;
      enable_attempts = 0;
      note_activity(test_server);
      note_activity(test_server);
      handle_output_frame(&replacement->frame, NULL);
      ok = check(
               replacement->wlr_output->enabled && !panel->wlr_output->enabled && enable_attempts == 1,
               "partial wake retried without a new event"
           )
          && ok;
      test_server->last_activity.tv_sec = 0;
      check_idle_timeout(test_server);
      ok = check(
               !replacement->wlr_output->enabled && test_server->screens_blanked,
               "working output did not idle after a partial wake"
           )
          && ok;
      fail_enable = NULL;
      test_server->next_wake_retry_ms = 0;
      note_activity(test_server);
      ok = ok
          && check(panel->wlr_output->enabled && !test_server->screens_blanked, "wake did not recover after retry")
          && check(!unused->enabled, "wake enabled an intentionally disabled output");
      wlr_output_destroy(unused);
      break;
    }
    case 'W':
      mark_blanked(test_server);
      break;
    case 'A': {
      // Headless scanout is already enabled, like a replacement output after wake.
      struct greeter_output* output = wl_container_of(test_server->outputs.next, output, link);
      handle_output_frame(&output->frame, NULL);
      ok = check(!test_server->screens_blanked, "wake left an enabled output blanked");
      break;
    }
    case 'm':
      note_pointer_activity(test_server);
      break;
    case 'k':
    case 'p':
    case 't':
      ok = send_power_input(command);
      break;
    case 'X':
      completed = true;
      break;
    default:
      ok = check(false, "unknown fixture command");
    }
  }
  const char reply = ok ? command : '!';
  if (write(fd, &reply, 1) != 1 || !ok) {
    failed = true;
    wl_display_terminate(test_server->display);
  }
  return 0;
}

static int deadline_expired(void* data) {
  (void)data;
  check(false, "fixture timed out");
  wl_display_terminate(test_server->display);
  return 0;
}

void __real_wl_display_run(struct wl_display* display);
void __wrap_wl_display_run(struct wl_display* display) {
  if (!check(test_server != NULL && headless != NULL, "production headless server not observed")) {
    return;
  }
  // A real seat keyboard lets the fixture assert compositor-side focus, even
  // though the headless backend supplies no physical input devices.
  struct wlr_keyboard keyboard;
  static const struct wlr_keyboard_impl impl = {.name = "lifecycle-test"};
  wlr_keyboard_init(&keyboard, &impl, "lifecycle-test");
  handle_new_input(&test_server->new_input, &keyboard.base);
  fixture_keyboard = &keyboard;
  struct wlr_touch touch;
  static const struct wlr_touch_impl touch_impl = {.name = "lifecycle-touch"};
  wlr_touch_init(&touch, &touch_impl, "lifecycle-touch");
  fixture_touch = &touch;
  handle_new_input(&test_server->new_input, &touch.base);
  struct wlr_pointer pointer;
  static const struct wlr_pointer_impl pointer_impl = {.name = "lifecycle-pointer"};
  wlr_pointer_init(&pointer, &pointer_impl, "lifecycle-pointer");
  handle_new_input(&test_server->new_input, &pointer.base);
  fixture_pointer = &pointer;
  struct wl_event_loop* loop = wl_display_get_event_loop(display);
  struct wl_event_source* commands = wl_event_loop_add_fd(loop, control[0], WL_EVENT_READABLE, command_ready, NULL);
  struct wl_event_source* deadline = wl_event_loop_add_timer(loop, deadline_expired, NULL);
  if (check(commands != NULL && deadline != NULL, "fixture event source creation failed")) {
    wl_event_source_timer_update(deadline, 20000);
    __real_wl_display_run(display);
  }
  if (commands != NULL) {
    wl_event_source_remove(commands);
  }
  if (deadline != NULL) {
    wl_event_source_remove(deadline);
  }
  wlr_pointer_finish(&pointer);
  wlr_touch_finish(&touch);
  wlr_keyboard_finish(&keyboard);
}

int main(int argc, char** argv) {
  if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, control) != 0 || fcntl(control[0], F_SETFD, FD_CLOEXEC) < 0) {
    perror("control socketpair");
    return 1;
  }
  char descriptor[32];
  snprintf(descriptor, sizeof(descriptor), "%d", control[1]);
  if (setenv("NOCTALIA_TEST_CONTROL_FD", descriptor, 1) != 0) {
    return 1;
  }
  const int result = greeter_compositor_main(argc, argv);
  close(control[0]);
  close(control[1]);
  if (result != 0 || failed || !completed) {
    return 1;
  }
  puts("compositor lifecycle: output destruction, reassignment and client admission passed");
  return 0;
}
