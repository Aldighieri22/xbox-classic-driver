"""
Xbox Classic (Original Xbox) USB Controller -> Virtual Xbox 360 (ViGEmBus) Bridge.

Reads raw 20-byte XID interrupt reports from an Original Xbox controller
(e.g., VID_045E & PID_0289) via WinUSB/libusb and maps all buttons, triggers,
thumbsticks, and rumble feedback to a virtual Xbox 360 controller via ViGEmBus.
"""

from __future__ import annotations

import argparse
import json
import signal
import struct
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import usb.core
import usb.util
import libusb_package

vg = None  # Imported lazily in ViGEmBridge so --monitor works without ViGEmBus


XID_REPORT_SIZE = 20

# Digital button bitmasks in byte 2 of the XID input report
DIGITAL_BUTTON_BITS = {
    "dpad_up": 0x01,
    "dpad_down": 0x02,
    "dpad_left": 0x04,
    "dpad_right": 0x08,
    "start": 0x10,
    "back": 0x20,
    "left_thumb": 0x40,
    "right_thumb": 0x80,
}

# Mapping from config target names to vgamepad XUSB_BUTTON constants
TARGET_BUTTON_NAMES = (
    "DPAD_UP",
    "DPAD_DOWN",
    "DPAD_LEFT",
    "DPAD_RIGHT",
    "START",
    "BACK",
    "LEFT_THUMB",
    "RIGHT_THUMB",
    "LEFT_SHOULDER",
    "RIGHT_SHOULDER",
    "GUIDE",
    "A",
    "B",
    "X",
    "Y",
)


@dataclass
class XIDState:
    """Decoded state of an Original Xbox controller 20-byte XID report."""

    buttons: dict[str, bool]
    analog_raw: dict[str, int]
    left_trigger: int
    right_trigger: int
    left_x: int
    left_y: int
    right_x: int
    right_y: int


def load_config(path: Path) -> dict[str, Any]:
    """Load configuration JSON from disk."""
    with path.open("r", encoding="utf-8") as f:
        return json.load(f)


def parse_xid_report(data: bytes, analog_threshold: int = 32) -> XIDState | None:
    """
    Parse a 20-byte Original Xbox XID input report.

    Layout:
      [0]     0x00
      [1]     0x14 (20 bytes)
      [2]     Digital buttons bitmask
      [3]     0x00 (reserved)
      [4..9]  Analog buttons: A, B, X, Y, Black, White (0..255)
      [10]    Left Trigger (0..255)
      [11]    Right Trigger (0..255)
      [12..19] Left X, Left Y, Right X, Right Y (4x signed int16 little-endian)
    """
    if len(data) < XID_REPORT_SIZE:
        return None

    digital_mask = data[2]
    a_val, b_val, x_val, y_val, black_val, white_val = data[4:10]
    lt, rt = data[10], data[11]
    lx, ly, rx, ry = struct.unpack_from("<hhhh", data, 12)

    buttons: dict[str, bool] = {
        name: bool(digital_mask & bit) for name, bit in DIGITAL_BUTTON_BITS.items()
    }
    analog_raw = {
        "a": a_val,
        "b": b_val,
        "x": x_val,
        "y": y_val,
        "black": black_val,
        "white": white_val,
    }
    for name, val in analog_raw.items():
        buttons[name] = val >= analog_threshold

    return XIDState(
        buttons=buttons,
        analog_raw=analog_raw,
        left_trigger=lt,
        right_trigger=rt,
        left_x=lx,
        left_y=ly,
        right_x=rx,
        right_y=ry,
    )


def apply_axis_deadzone(value: int, deadzone: int) -> int:
    """Apply symmetric deadzone with linear rescaling to signed 16-bit axis."""
    if abs(value) <= deadzone:
        return 0
    max_val = 32767
    sign = 1 if value > 0 else -1
    scaled = int((abs(value) - deadzone) / (max_val - deadzone) * max_val)
    return max(-32768, min(32767, sign * scaled))


def apply_trigger_deadzone(value: int, deadzone: int) -> int:
    """Apply deadzone to 8-bit unsigned trigger (0..255)."""
    if value <= deadzone:
        return 0
    return min(255, int((value - deadzone) / (255 - deadzone) * 255))


class XboxClassicUSB:
    """Manages USB communication with the Original Xbox controller via libusb/WinUSB."""

    def __init__(self, vid: int, pid: int, timeout_ms: int = 100) -> None:
        self.vid = vid
        self.pid = pid
        self.timeout_ms = timeout_ms
        self.dev: usb.core.Device | None = None
        self.ep_in: usb.core.Endpoint | None = None
        self.ep_out: usb.core.Endpoint | None = None

    def connect(self) -> None:
        """Find the USB device, claim interface 0, and locate interrupt endpoints."""
        self.dev = libusb_package.find(idVendor=self.vid, idProduct=self.pid)
        if self.dev is None:
            raise RuntimeError(
                f"Controle USB (VID=0x{self.vid:04X}, PID=0x{self.pid:04X}) não encontrado. "
                "Verifique se está conectado e com o driver WinUSB instalado (via Zadig)."
            )

        try:
            self.dev.set_configuration()
        except usb.core.USBError:
            # Device may already be configured by the host
            pass

        cfg = self.dev.get_active_configuration()
        intf = cfg[(0, 0)]
        usb.util.claim_interface(self.dev, intf.bInterfaceNumber)

        self.ep_in = usb.util.find_descriptor(
            intf,
            custom_match=lambda e: (
                usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN
                and usb.util.endpoint_type(e.bmAttributes) == usb.util.ENDPOINT_TYPE_INTR
            ),
        )
        self.ep_out = usb.util.find_descriptor(
            intf,
            custom_match=lambda e: (
                usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_OUT
                and usb.util.endpoint_type(e.bmAttributes) == usb.util.ENDPOINT_TYPE_INTR
            ),
        )

        if self.ep_in is None:
            raise RuntimeError("Endpoint Interrupt IN não encontrado na interface 0.")

    def read_report(self) -> bytes | None:
        """Read a single interrupt IN packet; returns None on timeout."""
        if self.dev is None or self.ep_in is None:
            raise RuntimeError("Dispositivo USB não conectado.")
        try:
            data = self.ep_in.read(self.ep_in.wMaxPacketSize, timeout=self.timeout_ms)
            return bytes(data)
        except usb.core.USBTimeoutError:
            return None

    def set_rumble(self, left_motor: int, right_motor: int) -> None:
        """Send 6-byte XID rumble packet to the controller."""
        if self.ep_out is None:
            return
        packet = bytes([0x00, 0x06, 0x00, left_motor & 0xFF, 0x00, right_motor & 0xFF])
        try:
            self.ep_out.write(packet, timeout=self.timeout_ms)
        except usb.core.USBError:
            pass

    def close(self) -> None:
        """Release USB interface and resources."""
        if self.dev is not None:
            try:
                self.set_rumble(0, 0)
                usb.util.dispose_resources(self.dev)
            except Exception:
                pass
            self.dev = None


class ViGEmBridge:
    """Maps XIDState to a virtual Xbox 360 controller via ViGEmBus."""

    def __init__(self, config: dict[str, Any], usb_dev: XboxClassicUSB) -> None:
        global vg
        if vg is None:
            import vgamepad as _vg
            vg = _vg
        self.config = config
        self.usb_dev = usb_dev
        self.gamepad = vg.VX360Gamepad()
        self.button_map = self._build_button_map(config.get("button_mapping", {}))

        if config.get("rumble_enabled", True):
            self.gamepad.register_notification(callback_function=self._on_rumble)

    @staticmethod
    def _build_button_map(raw_map: dict[str, str]) -> dict[str, int]:
        resolved: dict[str, int] = {}
        for src, dst in raw_map.items():
            dst_upper = dst.upper()
            if dst_upper not in TARGET_BUTTON_NAMES:
                raise ValueError(f"Botão de destino inválido no config.json: '{dst}'")
            attr_name = f"XUSB_GAMEPAD_{dst_upper}"
            resolved[src] = getattr(vg.XUSB_BUTTON, attr_name)
        return resolved

    def _on_rumble(
        self,
        client: Any,
        target: Any,
        large_motor: int,
        small_motor: int,
        led_number: int,
        user_data: Any,
    ) -> None:
        self.usb_dev.set_rumble(large_motor, small_motor)

    def update(self, state: XIDState) -> None:
        """Apply decoded XIDState to the virtual Xbox 360 controller."""
        for src_name, target_btn in self.button_map.items():
            if state.buttons.get(src_name, False):
                self.gamepad.press_button(button=target_btn)
            else:
                self.gamepad.release_button(button=target_btn)

        dz = self.config.get("deadzone", {})
        lt = apply_trigger_deadzone(state.left_trigger, dz.get("left_trigger", 0))
        rt = apply_trigger_deadzone(state.right_trigger, dz.get("right_trigger", 0))
        self.gamepad.left_trigger(value=lt)
        self.gamepad.right_trigger(value=rt)

        lx = apply_axis_deadzone(state.left_x, dz.get("left_stick", 0))
        ly = apply_axis_deadzone(state.left_y, dz.get("left_stick", 0))
        rx = apply_axis_deadzone(state.right_x, dz.get("right_stick", 0))
        ry = apply_axis_deadzone(state.right_y, dz.get("right_stick", 0))
        self.gamepad.left_joystick(x_value=lx, y_value=ly)
        self.gamepad.right_joystick(x_value=rx, y_value=ry)

        self.gamepad.update()


def run_monitor(usb_dev: XboxClassicUSB, threshold: int, show_raw: bool) -> None:
    """Print live decoded inputs in the terminal for testing and button mapping."""
    print("Modo monitor ativo. Pressione botões no controle (Ctrl+C para sair)...\n")
    last_line = ""
    while True:
        data = usb_dev.read_report()
        if data is None:
            continue
        state = parse_xid_report(data, analog_threshold=threshold)
        if state is None:
            continue
        pressed = [k for k, v in state.buttons.items() if v]
        line = (
            f"Btns={pressed} | LT={state.left_trigger:3d} RT={state.right_trigger:3d} | "
            f"L=({state.left_x:6d},{state.left_y:6d}) R=({state.right_x:6d},{state.right_y:6d})"
        )
        if show_raw:
            line = f"[{data.hex(' ')}] " + line
        if line != last_line:
            print(line)
            last_line = line


def run_bridge(usb_dev: XboxClassicUSB, config: dict[str, Any]) -> None:
    """Run the main USB -> ViGEmBus loop."""
    bridge = ViGEmBridge(config, usb_dev)
    threshold = int(config.get("analog_button_threshold", 32))
    print("Controle virtual Xbox 360 ativo via ViGEmBus! Pressione Ctrl+C para encerrar.")
    while True:
        data = usb_dev.read_report()
        if data is None:
            continue
        state = parse_xid_report(data, analog_threshold=threshold)
        if state is not None:
            bridge.update(state)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Driver User-Mode (WinUSB + ViGEmBus) para Controle Xbox Clássico"
    )
    parser.add_argument(
        "--config",
        type=Path,
        default=Path(__file__).with_name("config.json"),
        help="Caminho para o arquivo config.json",
    )
    parser.add_argument(
        "--monitor",
        action="store_true",
        help="Apenas lê e exibe os botões no terminal (não requer ViGEmBus)",
    )
    parser.add_argument(
        "--raw",
        action="store_true",
        help="Exibe também os bytes hexadecimais brutos no modo --monitor",
    )
    args = parser.parse_args()

    config = load_config(args.config)
    dev_cfg = config.get("device", {})
    vid = int(str(dev_cfg.get("vid", "0x045E")), 0)
    pid = int(str(dev_cfg.get("pid", "0x0289")), 0)
    timeout_ms = int(dev_cfg.get("poll_timeout_ms", 100))
    threshold = int(config.get("analog_button_threshold", 32))

    usb_dev = XboxClassicUSB(vid=vid, pid=pid, timeout_ms=timeout_ms)

    def handle_sigint(signum: int, frame: Any) -> None:
        raise KeyboardInterrupt

    signal.signal(signal.SIGINT, handle_sigint)

    try:
        usb_dev.connect()
        print(
            f"Conectado ao controle USB VID=0x{vid:04X} PID=0x{pid:04X} "
            f"(IN=0x{usb_dev.ep_in.bEndpointAddress:02X}, "
            f"OUT={f'0x{usb_dev.ep_out.bEndpointAddress:02X}' if usb_dev.ep_out else 'N/A'})"
        )
        if args.monitor:
            run_monitor(usb_dev, threshold=threshold, show_raw=args.raw)
        else:
            run_bridge(usb_dev, config)
    except KeyboardInterrupt:
        print("\nEncerrando driver...")
    except Exception as exc:
        print(f"Erro: {exc}", file=sys.stderr)
        return 1
    finally:
        usb_dev.close()
        time.sleep(0.05)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
