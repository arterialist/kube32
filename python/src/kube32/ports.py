"""USB serial ports of ESP32 boards."""
import os

NATIVE_USB_VID = 0x303A   # Espressif native USB-Serial/JTAG or USB OTG CDC-ACM
CH340_VID = 0x1A86        # WCH CH340/CH341/CH9102 USB-UART bridges
CP210X_VID = 0x10C4       # Silicon Labs CP210x USB-UART bridges
FTDI_VID = 0x0403         # FTDI FT232/FT2232 USB-UART bridges

UART_BRIDGE_VIDS = (CH340_VID, CP210X_VID, FTDI_VID)
PORT_VIDS = (
    (NATIVE_USB_VID, "native USB"),
    (CH340_VID, "CH340"),
    (CP210X_VID, "CP210x"),
    (FTDI_VID, "FTDI"),
)


class PortError(Exception):
    pass


def comports():
    import serial.tools.list_ports
    return serial.tools.list_ports.comports()


def board_ports(ports=None):
    """[(device, kind)] of ports matching known ESP32 USB vendor IDs, native USB first."""
    ports = comports() if ports is None else ports
    found = []
    for vid, kind in PORT_VIDS:
        for device in sorted(p.device for p in ports if p.vid == vid):
            found.append((device, kind))
    return found


def is_bridge(device, ports=None):
    """Whether `device` is a CH340 bridge that needs paced 256-byte flash blocks."""
    try:
        ports = comports() if ports is None else ports
    except Exception:
        return False
    return any(p.device == device and p.vid == CH340_VID for p in ports)


def is_uart_bridge(device, ports=None):
    """Whether `device` is an external USB-UART bridge (CH340, CP210x, or FTDI)."""
    try:
        ports = comports() if ports is None else ports
    except Exception:
        return False
    return any(p.device == device and p.vid in UART_BRIDGE_VIDS for p in ports)


def is_native_usb(device, ports=None):
    """Whether `device` is an Espressif native USB port (VID 0x303a)."""
    try:
        ports = comports() if ports is None else ports
    except Exception:
        return False
    return any(p.device == device and p.vid == NATIVE_USB_VID for p in ports)


def choose_port(explicit=None, ports=None):
    """The board's port: `explicit`, else KUBE32_SERIAL_PORT, else the one board connected. Raises PortError."""
    if explicit:
        return explicit
    if os.environ.get("KUBE32_SERIAL_PORT"):
        return os.environ["KUBE32_SERIAL_PORT"]
    found = board_ports(ports)
    if not found:
        raise PortError("no ESP32 board found (USB vendor ID 303a native USB, 1a86 CH340, 10c4 CP210x, 0403 FTDI): "
                        "connect one or pass --port")
    if len(found) > 1:
        raise PortError("%d boards are connected (%s): pass --port"
                        % (len(found), ", ".join("%s %s" % (d, kind) for d, kind in found)))
    return found[0][0]
