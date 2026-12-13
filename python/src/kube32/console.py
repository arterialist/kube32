"""`kube32 console`: a board's serial console. Prints what the board writes and sends the lines typed."""
import hashlib
import ssl
import sys
import threading
import time

OPEN_TIMEOUT = 10.0   # a board that just restarted is back on USB within a few seconds


def _certificate(data):
    """Only send a single public certificate to the board, never a key or trailing commands."""
    pem = data.strip()
    if (len(data) > 4095 or not pem.startswith(b"-----BEGIN CERTIFICATE-----") or
            not pem.endswith(b"-----END CERTIFICATE-----") or pem.count(b"-----BEGIN") != 1 or
            pem.count(b"-----END") != 1):
        raise ValueError("expected one public PEM certificate of at most 4095 bytes")
    try:
        der = ssl.PEM_cert_to_DER_cert(pem.decode("ascii"))
        ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT).load_verify_locations(cadata=der)
    except (ValueError, ssl.SSLError) as exc:
        raise ValueError("invalid API certificate") from exc
    canonical = ssl.DER_cert_to_PEM_cert(der).encode("ascii")
    if len(canonical) > 4095:
        raise ValueError("certificate exceeds 4095 bytes")
    return canonical, hashlib.sha256(der).hexdigest()


def _command(ser, data, expected, *, prefix=False, sensitive=False):
    ser.write_timeout = OPEN_TIMEOUT
    ser.reset_input_buffer()
    if ser.write(data) != len(data):
        raise OSError("incomplete write to serial port")
    end = time.monotonic() + OPEN_TIMEOUT
    response = bytearray()
    while time.monotonic() < end and len(response) < 32768:
        response.extend(ser.read(512))
        lines = response.split(b"\n")[:-1]
        for line in lines:
            if line.startswith(b"K32_ERR"):
                if sensitive:
                    raise ValueError("board rejected the credential")
                raise ValueError(line.decode("utf-8", "replace").strip())
            if prefix and line.startswith(expected):
                return line.strip()
            if line.strip() == expected:
                return lines
    raise TimeoutError("board did not confirm the console command")


def board_status(ser):
    line = _command(ser, b"K32_CMD:STATUS\n", b"K32_STATUS ", prefix=True, sensitive=True)
    return dict(item.split("=", 1) for item in line.decode("ascii").split() if "=" in item)


def install_token(ser, token):
    _command(ser, b"K32_CMD:TOKEN:" + token + b"\n", b"K32_OK token stored, rebooting", sensitive=True)


def admin_token(port, path):
    from .gateway import open_serial

    with open(path, "rb") as source:
        token = source.read(131)
    if token.endswith(b"\n"):
        token = token[:-2] if token.endswith(b"\r\n") else token[:-1]
    if (not 16 <= len(token) <= 128 or any(b < 33 or b > 126 for b in token)
            or token.startswith((b"k32w1.", b"k32p1."))):
        raise ValueError("expected a single administrator token of 16 to 128 printable ASCII characters without spaces")
    with open_serial(port) as ser:
        fields = board_status(ser)
        if fields.get("role") != "control-plane" or fields.get("tls") != "on":
            raise ValueError("administrator token requires a control board with TLS enabled")
        install_token(ser, token)
    print("Administrator token stored on %s. Control board rebooting." % port)
    return 0


def api_certificate(port, *, export=None, install=None):
    from .gateway import open_serial

    if install:
        with open(install, "rb") as source:
            pem, digest = _certificate(source.read(4096))
        with open_serial(port) as ser:
            _command(ser, b"K32_CMD:APICA:%d\n" % len(pem) + pem, b"K32_OK API trust stored, rebooting")
        print("Saved API certificate on %s. Worker rebooting with HTTPS enabled." % port)
    else:
        with open_serial(port) as ser:
            lines = _command(ser, b"K32_CMD:CERT\n", b"K32_OK cert")
        data = b"".join(line[9:].strip() + b"\n" for line in lines if line.startswith(b"K32_CERT "))
        pem, digest = _certificate(data)
        with open(export, "xb") as dest:
            dest.write(pem)
        print("Saved the control board's API certificate to %s." % export)
    print("Certificate SHA-256 %s" % digest)
    return 0


def run(port, stdin=None, stdout=None):
    import serial

    from .gateway import open_serial   # opens the port without resetting the board

    stdin = stdin or sys.stdin
    stdout = stdout or sys.stdout
    stop = threading.Event()

    def open_port(deadline):
        while True:
            try:
                return open_serial(port)
            except (serial.SerialException, OSError):
                if stop.is_set() or time.time() > deadline:
                    raise
                time.sleep(0.5)

    state = {"ser": open_port(time.time() + OPEN_TIMEOUT)}
    stdout.write("[console] %s at 115200 baud: lines typed go to the board (K32_CMD:STATUS), Ctrl-C quits\n" % port)
    stdout.flush()

    def reader():
        while not stop.is_set():
            ser = state["ser"]
            try:
                data = ser.read(4096)
            except (serial.SerialException, OSError, TypeError):
                if stop.is_set():
                    return
                stdout.write("\n[console] %s: lost, reopening\n" % port)
                stdout.flush()
                try:
                    ser.close()
                except (serial.SerialException, OSError):
                    pass
                try:
                    state["ser"] = open_port(float("inf"))
                except (serial.SerialException, OSError):
                    return
                continue
            if data:
                stdout.write(data.replace(b"\x1e", b"").decode("utf-8", "replace"))
                stdout.flush()

    thread = threading.Thread(target=reader, daemon=True)
    thread.start()
    try:
        for line in stdin:
            try:
                state["ser"].write(line.rstrip("\r\n").encode() + b"\n")
                state["ser"].flush()
            except (serial.SerialException, OSError):
                stdout.write("[console] %s: not connected, line dropped\n" % port)
                stdout.flush()
    except KeyboardInterrupt:
        pass
    stop.set()
    try:
        state["ser"].close()
    except (serial.SerialException, OSError):
        pass
    thread.join(1.0)
    return 0
