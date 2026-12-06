# mosaico-verify

End-to-end WebAssembly verification pod for the ESP-Mosaico board (`esp-mosaico`), left-slot Camera Module, and right-slot Interaction Module.

On `k32_init`, the pod runs a non-destructive hardware check across:

- 480x480 AMOLED display (`k32_display_info`)
- Right-slot Interaction Module: 6x WS2812 RGB LEDs (`k32_led_set`), AS312 PIR motion, GL5506 LDR light sensor, two buttons (`k32_interact_read`), and 38 kHz NEC IR transmitter (`k32_interact_ir_send_nec`)
- Left-slot Camera Module: `k32_camera_info`, hardware JPEG capture into a 192 KiB linear-memory buffer verifying the `0xFF 0xD8` SOI header (`k32_camera_capture_jpeg`), and PPA RGB565 preview blit to the AMOLED (`k32_camera_preview`)
- Chip die temperature (`esp32_chip_temp_read`)

## Build and deploy

```sh
make -C apps/mosaico-verify        # writes images/mosaico-verify.wasm (256 KiB linear memory)
kubectl apply -f examples/mosaico-verify-pod.yaml
kubectl logs mosaico-verify
```

`examples/mosaico-verify-pod.yaml` schedules the pod onto a node matching `kube32.io/board: esp-mosaico`, `hardware.kube32.io/camera: "true"`, and `hardware.kube32.io/interact: "true"`, and exposes a `mosaico-verify` Service on port 80 targeting port 7000.

## HTTP endpoints (port 7000)

| Request | Response |
| --- | --- |
| `GET /` | JSON hardware status of display, die temperature, Interaction Module, and Camera Module |
| `GET /snapshot.jpg` | Live hardware-encoded JPEG captured into Wasm linear memory (`image/jpeg`) |
| `POST /preview` | Blits one live camera frame to the 480x480 AMOLED |
| `POST /led?rgb=00ff00` | Sets all 6 WS2812 LEDs to the hex RGB color (defaults to `00ff80`) |
| `POST /ir` | Sends a 38 kHz NEC IR test frame (`address=0x00`, `command=0x10`) |
