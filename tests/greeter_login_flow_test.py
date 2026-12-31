#!/usr/bin/env python3
"""Exercise the real greeter/compositor with an isolated fake greetd daemon.

This checks IPC, UI, and process handoff; it does not emulate PAM, DRM, or a
distribution's desktop-session packages.
"""

from contextlib import contextmanager, suppress
import json
import os
from pathlib import Path
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def read_exact(peer, length):
    data = bytearray()
    while len(data) < length:
        chunk = peer.recv(length - len(data))
        require(chunk, "greeter disconnected before completing the conversation")
        data.extend(chunk)
    return data


def request(peer, expected_type):
    length = struct.unpack("=I", read_exact(peer, 4))[0]
    require(length <= 65536, "oversized IPC request")
    message = json.loads(read_exact(peer, length))
    require(message["type"] == expected_type, f"expected {expected_type}, got {message}")
    return message


def reply(peer, message):
    payload = json.dumps(message).encode()
    peer.sendall(struct.pack("=I", len(payload)) + payload)


@contextmanager
def private_services(mock):
    with subprocess.Popen(
        ["dbus-daemon", "--session", "--nofork", "--print-address=1"], stdout=subprocess.PIPE, text=True
    ) as bus:
        try:
            address = bus.stdout.readline().strip()
            require(address.startswith("unix:"), "private bus did not start")
            with subprocess.Popen(
                [mock, "--integration", address], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                text=True, bufsize=1
            ) as service:
                try:
                    require(select.select([service.stdout], [], [], 5)[0] and service.stdout.readline().strip() == "ready",
                            "private services did not start")
                    yield address, service
                    service.stdin.write("q")
                    service.stdin.flush()
                    require(service.wait(timeout=5) == 0, "private NetworkManager observed an unexpected request")
                finally:
                    if service.poll() is None:
                        service.terminate()
        finally:
            bus.terminate()


def run_login(compositor, client, root, outcome, outputs, stacked=False, fixture=None):
    runtime = root / "runtime"
    runtime.mkdir(exist_ok=True, mode=0o700)
    state = root / "state"
    state.mkdir(exist_ok=True)
    data = root / "data" / "wayland-sessions"
    data.mkdir(parents=True, exist_ok=True)
    session_script = root / "session.sh"
    session_script.write_text('printf "%s" "$1" > "$2"\n')
    marker = root / "session-started"
    marker.unlink(missing_ok=True)
    command = ["/bin/sh", str(session_script), "synthetic-session", str(marker)]
    (data / "noctalia-test.desktop").write_text(
        "[Desktop Entry]\nName=Noctalia Login Test\n"
        f"Exec={' '.join(command)}\nDesktopNames=NoctaliaTest;\n"
    )
    config_path = state / "greeter.toml"
    # The commenter's appearance, cursor, keyboard, and output settings from #86.
    original = b'''# Keep the administrator's configuration intact.
[appearance]
hide_logo = true
password_style = "random"
[cursor]
size = 24
theme = "Afterglow Joris"
[keyboard]
numlock = true
[output]
scale = 1.25
[user]
default = "noctalia-login-test"
[session]
last = "Noctalia Login Test"
'''
    if stacked:
        original += b'\n[layout]\nlogin_mode="stacked"\nclock_order="date-first"\npower_mode="buttons"\n'
    if outcome.startswith("wifi"):
        original += b'show_wifi=true\n'
    if outcome.endswith("-icons"):
        original += b'show_battery=true\n[layout.login]\nanchor="top-center"\n'
    if outcome.endswith(("-multi", "-hotplug", "-second")):
        original += b'\n[layout.outputs.HEADLESS-2]\nshow_wifi=false\n'
    config_path.write_bytes(original)
    env = os.environ.copy()
    env["DBUS_SYSTEM_BUS_ADDRESS"] = f"unix:path={root / 'no-bus'}"
    for key in ("GREETER_LOGIN_FIXTURE", "GREETER_LOGIN_TWO_ACCOUNTS", "NOCTALIA_GREETER_DUMMY_USERS"):
        env.pop(key, None)
    if "-click" in outcome:
        env["GREETER_LOGIN_TWO_ACCOUNTS"] = "1"
    if fixture:
        env.update(DBUS_SYSTEM_BUS_ADDRESS=fixture[0], GREETER_LOGIN_FIXTURE=outcome)
    for key in ("WAYLAND_DISPLAY", "WAYLAND_SOCKET", "DBUS_SESSION_BUS_ADDRESS"):
        env.pop(key, None)
    env.update(
        LP_NUM_THREADS="2",
        XDG_RUNTIME_DIR=str(runtime),
        XDG_DATA_DIRS=str(data.parent),
        NOCTALIA_GREETER_STATE_DIR=str(state),
        GREETD_SOCK=str(root / "greetd.sock"),
        GREETER_BIN=client,
        WLR_BACKENDS="headless",
        WLR_HEADLESS_OUTPUTS=str(outputs),
        WLR_RENDERER="pixman",
        LIBGL_ALWAYS_SOFTWARE="1",
        NOCTALIA_GREETER_LOG="stderr",
    )
    socket_path = Path(env["GREETD_SOCK"])
    socket_path.unlink(missing_ok=True)
    Path(str(socket_path) + ".confirm").unlink(missing_ok=True)
    log_path = root / f"{outcome}-{outputs}.log"
    with socket.socket(socket.AF_UNIX) as server, log_path.open("w+") as log:
        server.bind(str(socket_path))
        server.listen(1)
        server.settimeout(10)
        process = subprocess.Popen(
            [compositor], env=env, stdout=log, stderr=log, start_new_session=True
        )
        try:
            with server.accept()[0] as peer:
                peer.settimeout(10)
                if outcome == "resume":
                    # A subscription message is emitted only after the match is installed locally.
                    deadline = time.monotonic() + 5
                    while "watching logind PrepareForSleep" not in log_path.read_text():
                        require(process.poll() is None and time.monotonic() < deadline, "resume monitor did not start")
                        time.sleep(0.01)
                    fixture[1].stdin.write("s")
                    fixture[1].stdin.flush()
                    require(not select.select([peer], [], [], 0.25)[0] and process.poll() is None,
                            "PrepareForSleep(true) exited the greeter")
                    fixture[1].stdin.write("r")
                    fixture[1].stdin.flush()
                    require(process.wait(timeout=5) == 0, "resume did not release the greeter/compositor for restart")
                    require("resume: greeter exited cleanly" in log_path.read_text(), "greeter did not exit cleanly on resume")
                    print("login flow: PrepareForSleep resume exited for restart")
                    return
                disconnect = ("Wi-Fi password prompt ready for disconnect", "d")
                commands = {
                    "wifi-rows": [("reorder Wi-Fi rows", "o"), ("restore Wi-Fi rows", "n"),
                                  ("remove pressed Wi-Fi row", "l"), ("expand Wi-Fi rows", "a")],
                    "wifi-mesh": [("replace Wi-Fi access point", "m")],
                    "wifi-downgrade": [("replace Wi-Fi access point", "e")],
                    "wifi-rescan": [("remove highlighted Wi-Fi network", "l")],
                    "wifi-rescan-grow": [("hide Wi-Fi list with Rescan highlighted", "g"),
                                         ("grow Wi-Fi list with Rescan highlighted", "a")],
                    "wifi-disconnect": [disconnect],
                    "wifi-ap-disconnect": [("invalidate selected Wi-Fi network", "l"), disconnect],
                    "wifi-ssid-disconnect": [("invalidate selected Wi-Fi network", "u"), disconnect],
                    "wifi-security-disconnect": [("invalidate selected Wi-Fi network", "v"), disconnect],
                }
                interruption = outcome.startswith("wifi-interrupt-")
                if interruption:
                    _, _, first, _, losses, *_ = outcome.split('-')
                    setup = {"new": "f", "saved": "b", "open": "!"}[first]
                    commands[outcome] = [("prepare interruption fixture", setup)]
                    for index, loss in enumerate("" if outcome.endswith("-hotplug") else losses):
                        commands[outcome] += [(f"apply interruption event {index}", loss),
                                              (f"interrupted typing finished {index}", None)]
                    commands[outcome].append(("waiting for login confirmation test", None))
                for message, command_key in commands.get(outcome, ()):
                    deadline = time.monotonic() + 25
                    while message not in log_path.read_text():
                        require(process.poll() is None and time.monotonic() < deadline, f"client did not request: {message}")
                        time.sleep(0.01)
                    if command_key:
                        fixture[1].stdin.write(command_key)
                        fixture[1].stdin.flush()
                    elif interruption:
                        require(not select.select([peer], [], [], 0)[0], "interrupted Wi-Fi typing reached greetd")
                if interruption:
                    Path(str(socket_path) + ".confirm").touch()
                if outcome.startswith("wifi-rescan"):
                    require(process.wait(timeout=10) == 0, "Rescan fixture failed")
                    require(select.select([fixture[1].stdout], [], [], 2)[0]
                            and fixture[1].stdout.readline().strip() == "rescan requested", "no scan on the private bus")
                    print("login flow: wifi-rescan passed")
                    return
                if outcome in ("wifi", "wifi-rows", "wifi-mesh", "wifi-space"):
                    require(select.select([fixture[1].stdout], [], [], 25)[0]
                            and fixture[1].stdout.readline().strip() == "activation held",
                            "mock did not receive the Wi-Fi credential while the reply was withheld")
                create = request(peer, "create_session")
                require(create["username"] == "noctalia-login-test", "wrong login user")
                reply(peer, {
                    "type": "auth_message",
                    "auth_message_type": "secret",
                    "auth_message": "Password:",
                })
                credential = request(peer, "post_auth_message_response")
                require(credential.get("response") == "synthetic-test-token", "password input was changed")
                if outcome == "auth-error":
                    reply(peer, {
                        "type": "error",
                        "error_type": "auth_error",
                        "description": "pam_authenticate: AUTH_ERR",
                    })
                else:
                    reply(peer, {"type": "success"})
                    start = request(peer, "start_session")
                    require(start["cmd"] == command, f"wrong session argv: {start}")
                    require(set(start["env"]) == {
                        "XDG_SESSION_TYPE=wayland",
                        "XDG_CURRENT_DESKTOP=NoctaliaTest",
                        "XDG_SESSION_DESKTOP=NoctaliaTest",
                    }, f"wrong session environment: {start}")
                    if outcome == "start-error":
                        reply(peer, {
                            "type": "error",
                            "error_type": "error",
                            "description": "Synthetic session failure",
                        })
                    else:
                        # Do not acknowledge the handoff immediately: the greeter
                        # must stay alive until the daemon confirms start_session.
                        require(
                            not select.select([peer], [], [], 0.2)[0],
                            "greeter exited or repeated a request before start acknowledgement",
                        )
                        require(
                            process.poll() is None,
                            "compositor exited before start acknowledgement",
                        )
                        reply(peer, {"type": "success"})
                if outcome != "success" and not outcome.startswith("wifi"):
                    request(peer, "cancel_session")
                    reply(peer, {"type": "success"})
                    require(
                        not select.select([peer], [], [], 0.3)[0],
                        "failed login disconnected or automatically repeated",
                    )
                    require(process.poll() is None, "failed login terminated the compositor")
                    require(not marker.exists(), "failed login started a session")
                    os.killpg(process.pid, signal.SIGTERM)
                else:
                    require(process.wait(timeout=10) == 0, "compositor failed during handoff")
                    log.flush()
                    require(
                        "login flow: session handoff completed" in log_path.read_text(),
                        "greeter did not exit cleanly after start acknowledgement",
                    )
                    # Model greetd launching the accepted command once its greeter
                    # process has released the display. Execute only our fixture.
                    subprocess.run(command, check=True, timeout=5)
                    require(marker.read_text() == "synthetic-session", "session command did not run")
                    if outcome.startswith("wifi"):
                        text = log_path.read_text()
                        require(all(secret not in text for secret in ("synthetic-test-token", "new-test-pass")),
                                "greeter printed a fixture credential")
                require(config_path.read_bytes() == original, "login rewrote greeter.toml")
                sync = (state / "sync.toml").read_text()
                require("Noctalia Login Test" in sync, "last session was not migrated or saved")
        except Exception:
            if outcome.startswith("wifi-interrupt-"):
                with suppress(subprocess.TimeoutExpired):
                    process.wait(timeout=0.5)
            log.flush()
            print(log_path.read_text(), file=sys.stderr)
            raise
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGTERM)
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait(timeout=5)
    print(f"login flow: {outcome}, {outputs} output(s) passed")


def run_wake(compositor, client, root):
    root.mkdir()
    state = root / "state"
    state.mkdir()
    runtime = root / "runtime"
    runtime.mkdir(mode=0o700)
    stub = root / "systemctl"
    stub.write_text('#!/bin/sh\nprintf "%s\\n" "$*" >> "$NOCTALIA_GREETER_TEST_POWER_LOG"\n')
    stub.chmod(0o755)
    (root / "loginctl").symlink_to(stub)
    (state / "greeter.toml").write_text('[layout]\npower_mode="buttons"\n[layout.appearance]\nvisible=false\n')
    (state / "sync.toml").write_text(
        '[session.power]\nsuspend="systemctl suspend"\nreboot="systemctl reboot"\nshutdown="systemctl poweroff"\n'
    )
    env = os.environ.copy()
    for key in ("WAYLAND_DISPLAY", "WAYLAND_SOCKET", "GREETD_SOCK", "DBUS_SESSION_BUS_ADDRESS"):
        env.pop(key, None)
    env.update(XDG_RUNTIME_DIR=str(runtime), NOCTALIA_GREETER_STATE_DIR=str(state), GREETER_BIN=client,
               GREETER_LOGIN_FIXTURE="wake", WLR_BACKENDS="headless", WLR_HEADLESS_OUTPUTS="1",
               WLR_RENDERER="pixman", LIBGL_ALWAYS_SOFTWARE="1", NOCTALIA_GREETER_LOG="stderr",
               DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={root / 'no-bus'}",
               NOCTALIA_GREETER_TEST_POWER_LOG=str(root / "actions"), PATH=f"{root}:{env['PATH']}")
    socket_path = root / "fake-greetd"
    env["GREETD_SOCK"] = str(socket_path)
    with socket.socket(socket.AF_UNIX) as fake:
        fake.bind(str(socket_path))
        fake.listen(1)
        result = subprocess.run([compositor], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, timeout=25)
    require(result.returncode == 0 and "wake input: key, pointer and touch passed" in result.stdout, result.stdout)


def main():
    compositor, client, mock, lifecycle = map(os.path.abspath, sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="noctalia-login-") as temporary:
        root = Path(temporary)
        for outputs in (1, 2):
            directory = root / str(outputs)
            directory.mkdir()
            # Repeat success with the same state to exercise the post-migration
            # startup path, as when greetd restarts the greeter after logout.
            for outcome in ("success", "success", "auth-error", "start-error"):
                run_login(compositor, client, directory, outcome, outputs)
        for outcome in ("auth-error", "success"):
            run_login(compositor, client, root, outcome, 1, stacked=True)
        with private_services(mock) as fixture:
            run_login(compositor, client, root, "wifi", 1, stacked=True, fixture=fixture)
            run_login(compositor, client, root, "resume", 1, fixture=fixture)
            run_login(compositor, client, root, "success", 1, fixture=fixture)
        for outcome in ("wifi-disconnect", "wifi-ap-disconnect", "wifi-ssid-disconnect", "wifi-security-disconnect"):
            with private_services(mock) as fixture:
                run_login(compositor, client, root, outcome, 1, stacked=True, fixture=fixture)
        for outcome in ("wifi-rows", "wifi-mesh", "wifi-space", "wifi-rescan", "wifi-rescan-grow", "wifi-downgrade"):
            with private_services(mock) as fixture:
                run_login(compositor, client, root, outcome, 1, stacked=True, fixture=fixture)
        interruption_cases = (
            (first, selection, losses)
            for first in ("new", "open", "saved")
            for selection in ("mouse", "keyboard")
            for losses in ("lwd", "djl", "hjl", "wlh")
        )
        for first, selection, losses in interruption_cases:
            with private_services(mock) as fixture:
                run_login(compositor, client, root, f"wifi-interrupt-{first}-{selection}-{losses}",
                          1, stacked=True, fixture=fixture)
        for position in (1, 3, 5, 7, 9):
            with private_services(mock) as fixture:
                run_login(compositor, client, root, f"wifi-interrupt-new-mouse-w-click{position}",
                          1, stacked=True, fixture=fixture)
        for gesture, outputs in (("release", 1), ("missing", 1), ("second", 2)):
            with private_services(mock) as fixture:
                run_login(compositor, client, root, f"wifi-interrupt-new-mouse-w-click-{gesture}",
                          outputs, stacked=True, fixture=fixture)
        with private_services(mock) as fixture:
            run_login(compositor, client, root, "wifi-interrupt-new-mouse-w-icons", 1, stacked=True, fixture=fixture)
        with private_services(mock) as fixture:
            run_login(compositor, client, root, "wifi-interrupt-new-mouse-w-multi", 2, stacked=True, fixture=fixture)
        with private_services(mock) as fixture:
            run_login(lifecycle, client, root, "wifi-interrupt-new-mouse-w-hotplug", 2, stacked=True, fixture=fixture)
        run_wake(lifecycle, client, root / "wake")


if __name__ == "__main__":
    main()
