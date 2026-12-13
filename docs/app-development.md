# Writing pods

A pod is a WebAssembly module that the node runs in its wasm3 interpreter. It communicates with the node through host imports in the `env` module and entry point exports declared in `include/runtime/k32_app_abi.h`.

---

## Two kinds of pod

| Kind | Exports | Execution model |
| --- | --- | --- |
| Request pod | `k32_alloc`, `k32_handle`; optionally `k32_init`, `k32_tick`, `k32_event`, `k32_restored` | HTTP workers call `k32_handle` once per request. A timer calls `k32_tick`. Channel events arrive in `k32_event`. |
| Entry-point pod | `_start`, `app_main`, or `main` | Runs on the pod's own thread (requires a board with PSRAM). Loops on its own and exits when the function returns. |

A module can export both. The runtime looks up entry points in the order `_start`, `app_main`, `main`. `k32_init` runs once when the container starts, and a non-zero return fails the pod with `StartError` (`k32_init returned <n>`). The simulator and boards call `k32_tick` once per second (or per `kube32.io/tick-interval`). While `k32_tick` returns a positive value, they schedule the next tick 10 ms from the tick's start time; if a tick takes 10 ms or longer on a pod worker, the next tick starts immediately with zero sleep gap (yielding briefly once a second for housekeeping). The first tick comes after `k32_init` returns. On boards without PSRAM, all pod calls share one interpreter stack, and entry-point pods cannot start. On those boards, use pods with `k32_handle`, `k32_tick` and `k32_event`.

### Request block

Before each `k32_handle` call, the host allocates a guest buffer with `k32_alloc(size)` (`size` is the block length plus one), copies the request into it, and calls `k32_handle(ptr, len)`. The block format is:

```
METHOD SP PATH[?QUERY] LF
(Header-Name ":" SP value LF)*
LF
body bytes
```

The host forwards `Cookie`, `Content-Type`, `X-Request-Id`, and `X-Forwarded-For`. The guest writes the response with `k32_resp_begin`, optional `k32_resp_header` calls, zero or more `k32_resp_write` calls, and `k32_resp_end`. Headers set with `k32_resp_header` before `k32_resp_begin` or `k32_resp_asset` are kept and sent with the response; headers that repeat (such as `Set-Cookie`) accumulate, and passing an empty value before the response starts withdraws pending headers of that name (case-insensitive). The host streams the body with HTTP chunked transfer encoding. If `k32_handle` returns without starting a response, the client receives `500 {"error":"pod_failure","message":"workload produced no response"}`.

The request block, including headers and a trailing zero byte, must fit in the memory left after the module's data and stack. If `k32_alloc` returns zero or the block would extend past the allocation, HTTP callers receive `413` and the host skips `k32_handle`. The embedded echo module can serve small requests with `4Ki` of linear memory. Give it `32Ki` to handle the full 16 KiB request block.

If the handler traps or a write fails before the first chunk leaves the board, the server discards the partial response and returns `500`. Once streaming has started, the server closes the connection without a final chunk. Clients must check that the transfer completed before using the body. Local probes and Service calls also treat interrupted responses as failures.

`k32_event(topic_ptr, topic_len, ptr, len)` receives its topic and payload through `k32_alloc` in the same way. It receives messages published on topics listed in the pod's `kube32.io/event-topics` annotation.

---

## Host ABI

All imports belong to the `env` module (`src/runtime/app_pod.cpp`, `src/runtime/host_functions.cpp`). `kube32 check` rejects unknown imports or signatures.

| Group | Imports | Signatures | Needs | Details |
| --- | --- | --- | --- | --- |
| HTTP response | `k32_resp_begin`, `k32_resp_header`, `k32_resp_write`, `k32_resp_end`, `k32_resp_asset` | `v(iii)`, `v(iiii)`, `i(ii)`, `v()`, `i(iii)` | nothing | [Networking](networking.md) |
| HTTP calls | `k32_http_call`, `k32_http_status` | `i(iiiiiiiiiiii)`, `i()` | `securityContext.capabilities.add: ["SERVICE_CALL"]` | [Networking](networking.md) |
| Events and channels | `k32_event_emit`, `k32_publish`, `kube32_channel_open/send/recv/close` | `i(iiii)`, `i(iiii)`, `i(ii)`, `i(iii)`, `i(iiii)`, `i(i)` | `hardware.kube32.io/ipc` (`CHANNEL_IPC`) | [Networking](networking.md) |
| Node services | `k32_log`, `k32_time_ms`, `k32_unix_time_ms`, `k32_random`, `k32_env_get`, `k32_mem_stats`, `esp32_delay_ms`, `esp32_get_time_us` | `v(ii)`, `I()`, `I()`, `i()`, `i(iiii)`, `i(ii)`, `v(i)`, `I()` | nothing | `include/runtime/k32_app_abi.h` |
| Linear algebra | `k32_matvec_i8`, `k32_matvec_i4`, `k32_matmul_i8`, `k32_matmul_i4`, `k32_matvec_f32_i8`, `k32_vecmat_f32_i8`, `k32_softmax_f32`, `k32_rmsnorm_f32`, `k32_quantize_i8`, `k32_rope_f32`, `k32_swiglu_f32`, `k32_add_f32`, `k32_argmax_f32`, `k32_fft_q15`, `k32_add_f32_i8`, `k32_quantize_i8_static`, `k32_conv3x3_i8`, `k32_attention_f32_i8`, `k32_attention_full_f32_i8` | `i(iiiifiii)`, `i(iiiifiii)`, `i(iiiiiiiii)`, `i(iiiiiiiii)`, `i(iiiifiiii)`, `i(iiiiiiii)`, `i(ii)`, `i(iiiiif)`, `i(iiiii)`, `i(iiiii)`, `i(iii)`, `i(iii)`, `i(ii)`, `i(iiiii)`, `i(iifi)`, `i(iifi)`, `i(iiiiifiiiiiiiii)`, `i(iiiiiifiiiiiii)`, `i(iiiiiifiiiiiii)` | nothing | [Linear algebra](#linear-algebra) |
| Storage | `k32_fs_open/read/write/close/size/list/remove` | `i(iii)`, `i(iii)`, `i(iii)`, `i(i)`, `i(i)`, `i(iiii)`, `i(ii)` | `hardware.kube32.io/sd` (`SD`) and a volume claim | [Storage](storage.md) |
| Blobs | `k32_blob_open`, `k32_blob_size`, `k32_blob_read`, `k32_blob_mapped`, `k32_blob_close` | `i(ii)`, `i(i)`, `i(iiii)`, `i(i)`, `i(i)` | the blob's name in `kube32.io/blobs` | [Blobs](storage.md#blobs) |
| Raster kernels | `k32_raster_columns`, `k32_raster_spans` | `i(iiiiiiiii)`, `i(iiiiiii)` | nothing | [Raster kernels](#raster-kernels) |
| Display, input, LED | `k32_display_text`, `k32_display_rect`, `k32_display_bar`, `k32_display_blit`, `k32_display_blit_pal`, `k32_display_info`, `k32_touch_read`, `k32_key_read`, `k32_led_set` | `i(iiiiii)`, `i(iiiii)`, `i(iiiiiii)`, `i(iiiii)`, `i(iiiiii)`, `i(iii)`, `i(ii)`, `i()`, `i(ii)` | `hardware.kube32.io/tft-display` (`DISPLAY`), `touch` (`TOUCH`), `keyboard` (`KEYBOARD`), `led` (`LED`) | [Peripherals](peripherals.md), [Capability firewall](architecture/capability-firewall.md) |
| Audio | `k32_tone`, `k32_audio_play`, `k32_mic_read` | `i(iii)`, `i(iiii)`, `i(iii)` | `hardware.kube32.io/speaker` (`SPEAKER`), `microphone` (`MICROPHONE`) | [Speaker and microphone](peripherals.md#speaker-and-microphone) |
| Mosaico Interaction | `k32_interact_read`, `k32_interact_led_set`, `k32_interact_ir_send_nec` | `i(i)`, `i(ii)`, `i(ii)` | `hardware.kube32.io/interact` (`INTERACT`) | [ESP-Mosaico expansion modules](peripherals.md#esp-mosaico-expansion-modules) |
| Mosaico Camera | `k32_camera_info`, `k32_camera_capture_jpeg`, `k32_camera_capture_tensor`, `k32_camera_preview` | `i(i)`, `i(iii)`, `i(iiii)`, `i()` | `hardware.kube32.io/camera` (`CAMERA`; `preview` also needs `DISPLAY`) | [ESP-Mosaico expansion modules](peripherals.md#esp-mosaico-expansion-modules) |
| ESP32 peripherals | `esp32_gpio_set_mode/write/read`, `esp32_adc_read`, `esp32_i2c_write/read`, `esp32_uart_write/read` | `i(ii)`, `i(ii)`, `i(i)`, `i(i)`, `i(iiii)`, `i(iiii)`, `i(iii)`, `i(iii)` | `esp32.io/*` resources | [Peripherals](peripherals.md), [GPIO and other peripherals](peripherals.md) |
| Chip temperature | `esp32_chip_temp_read` | `i(i)` | `hardware.kube32.io/chip-temp` (`CHIP_TEMP`) | [Peripherals](peripherals.md) |
| Infrared (RMT) | `esp32_rmt_send`, `esp32_rmt_receive` | `i(ii)`, `i(ii)` | `esp32.io/rmt-tx`, `esp32.io/rmt-rx` | [Peripherals](peripherals.md#infrared-rmt) |
| Hardware need | `k32_need` | `i(ii)` | nothing; it names devices the manifest lists | [Following hardware](#following-hardware), [Hardware-following pods](migration.md#hardware-following-pods) |

Calls without the required resource or capability return `K32_ERR_PERM` (`-1`) and log a firewall violation.

`k32_resp_asset(path, len, status)` streams a file from the pod's image bundle (`images/web/<name>/` for embedded images, `kube32/images/<name>/` on the card for `wasm://sd/<name>` images) without copying it into linear memory (`status` `0` means `200`; `HEAD` requests are supported). It serves the `.gz` variant when the client accepts gzip, or replies `406` if only the `.gz` file exists and the client refuses gzip. When the file does not exist it returns `K32_ERR_NOENT` (`-2`) without sending anything and leaves earlier headers pending.

`k32_http_call(method, method_len, url, url_len, headers, headers_len, body, body_len, resp, resp_cap, *resp_len, timeout_ms)` sends a synchronous HTTP request to `http://<host>[:<port>]/path` or `https://<host>[:<port>]/path` (`timeout_ms` `0` defaults to `5000` ms, maximum `60` s). The host of an `http://` URL resolves as a Kubernetes DNS name does in a pod: `<service>`, `<service>.<ns>`, `<service>.<ns>.svc` and `<service>.<ns>.svc.cluster.local` name Services; IPv4 addresses, other DNS names and a `<name>.<name>` that is no Service name hosts outside the cluster. An `https://` host is always outside the cluster: the control plane makes the TLS connection and verifies the certificate against the common public CAs, for pods on workers through its egress gateway. A Service target on the same node is called in-process; one on another node is called over HTTP/1.1. A Service target receives `Content-Type`, `Cookie`, `X-Request-Id`, and `Accept-Encoding` from the caller's headers; a host outside the cluster receives every caller header except the hop-by-hop ones. NetworkPolicy egress rules apply to all of them. It copies up to `resp_cap` response bytes into `resp`, stores the byte count in `*resp_len`, and returns the HTTP status or a negative error: `K32_ERR_PERM` (`-1`, no capability, denied by NetworkPolicy, or refused by the egress gateway), `K32_ERR_NOENT` (`-2`, also a host name that does not resolve), `K32_ERR_IO` (`-5`), `K32_ERR_TOOBIG` (`-7`, after copying the first `resp_cap` bytes; `k32_http_status()` returns the response's status), `K32_ERR_BUSY` (`-16`, every TLS session in use), `K32_ERR_LOOP` (`-40`, self-call or cycle across pods detected via `X-Kube32-Call-Chain`), `K32_ERR_TLS` (`-71`, TLS handshake failed), `K32_ERR_NOTSUP` (`-95`, `https://` in a cluster without TLS), `K32_ERR_TIMEOUT` (`-110`), `K32_ERR_CONNREFUSED` (`-111`), `K32_ERR_HOSTUNREACH` (`-113`), or `K32_ERR_CERT` (`-129`, certificate not accepted). See [Networking](networking.md#calls-from-pods-with-k32_http_call) and [HTTPS](networking.md#https).

`k32_unix_time_ms()` returns the node's wall clock in Unix milliseconds, or `0` while the clock is not set. The control plane sets its clock over SNTP when it has an uplink. `k32_time_ms()` counts milliseconds since the node booted.
`esp32_rmt_send(durations_us, count)` sends one IR frame (mark and space durations in microseconds, mark first) on the pod's RMT TX channel and returns `count` once the frame is out, or `K32_ERR_PERM` (`-1`), `K32_ERR_INVAL` (`-22`, an empty, overlong, or zero-duration frame), or `K32_ERR_FAULT` (`-14`). `esp32_rmt_receive(out_us, cap)` never waits: it copies the oldest frame the pod's RMT RX channel captured and returns its duration count, or `K32_ERR_AGAIN` (`-11`) when none is queued, `K32_ERR_TOOBIG` (`-7`, the first `cap` durations copied and the frame dropped), or `K32_ERR_PERM` (`-1`). Poll it from `k32_tick`; see [Peripherals](peripherals.md#infrared-rmt) for pins, carrier, and the receive queue.

### Linear algebra

The `k32_matvec_*`, `k32_matmul_*`, `k32_vecmat_f32_i8` and `k32_softmax_f32` imports run the products of small quantized neural networks in native code instead of the interpreter, and the element-wise imports below run the steps between them. Any pod can call them; a pod that does not import them does not get them. Weights are rows of int8 (or int4) values with one float scale per row:

| Import | Computes |
| --- | --- |
| `k32_matvec_i8(out, w, w_scale, x, x_scale, rows, cols, row_stride)` | `out[r] = (float)(sum over c of w[r][c] * x[c]) * (w_scale[r] * x_scale)` for int8 `w` and int8 `x` |
| `k32_matvec_i4(...)` | The same for int4 weights, two a byte: column `2j` in the low nibble, `2j + 1` in the high nibble, each signed |
| `k32_matmul_i8(out, w, w_scale, x, x_scale, rows, cols, row_stride, n)` | The product for `n` vectors: `out[p * rows + r] = (float)(sum over c of w[r][c] * x[p * cols + c]) * (w_scale[r] * x_scale[p])`, with `x` holding the `n` int8 vectors one after another and `x_scale` their `n` float scales |
| `k32_matmul_i4(...)` | The same for int4 weights |
| `k32_matvec_f32_i8(out, w, w_scale, x, alpha, rows, cols, row_stride, scale_stride)` | `out[r] = ((sum over c of x[c] * (float)w[r][c]) * w_scale[r]) * alpha` for a float `x`, such as attention scores over an int8 key cache |
| `k32_vecmat_f32_i8(out, w, w_scale, x, rows, cols, row_stride, scale_stride)` | `out[c] = sum over r of (x[r] * w_scale[r]) * (float)w[r][c]`, a weighted sum of int8 rows, such as attention over a value cache |
| `k32_softmax_f32(x, n)` | `x[i] = k32_expf(x[i] - max) / sum` in place |
| `k32_attention_f32_i8(out, kq, ks, vq, vs, q, scale, heads, kvh, hs, kv_stride, pos0, n, att)` | The attention of `n` query positions `pos0 .. pos0 + n - 1` over an int8 KV cache, every head in one call: for position `p` and head `h` (KV head `h / (heads / kvh)`), `k32_matvec_f32_i8` of `q`'s head against key rows `0 .. p` (row `r` at `kq + r * kv_stride + kh * hs`, scale `ks[r * kvh + kh]`) with `alpha = scale` into `att`, `k32_softmax_f32` over them, and `k32_vecmat_f32_i8` over the value rows (`vq`, `vs`, the same layout) into head `h` of the position's `out`: the bits of those three calls per head. `q` and `out` hold `n` vectors of `heads x hs` floats, `att` is scratch of `pos0 + n` floats, `kv_stride` `0` packs the rows |
| `k32_attention_full_f32_i8(out, kq, ks, vq, vs, q, scale, heads, kvh, hs, kv_stride, rows, n, att)` | The same with every one of the `n` positions attending to key rows `0 .. rows - 1`, for a model whose positions see the whole window; `att` is scratch of `n x (heads / kvh) x rows` floats |
| `k32_fft_q15(re, im, n, tw_re, tw_im)` | The butterflies of an `n`-point radix-2 FFT in place over int32 `re` and `im` given in bit-reversed order, with `n / 2` Q15 twiddles: at sizes 2, 4, .., `n`, `t = W x[b]` with each part an int64 sum of products rounded as `(p + 16384) >> 15`, then `x[b] = x[a] - t`, `x[a] = x[a] + t` |

The element-wise imports work on `count` vectors of `n` floats that follow each other, such as the positions of a batch or the heads of one position, in one call:

| Import | Computes |
| --- | --- |
| `k32_rmsnorm_f32(out, x, w, n, count, eps)` | `out = w * (x * r)` with `r = 1 / sqrt(ss / n + eps)` and `ss` the sum of `x^2` from `0` in order, for each vector; `w` holds `n` floats. `out` may be `x` |
| `k32_quantize_i8(q, scale, x, n, count)` | `q = round(x * (127 / max abs x))`, half away from zero, clamped to `-127..127` (`0` for NaN), and `scale = max abs x / 127`, for each vector: `q` receives `count x n` int8 values, `scale` `count` floats, the `x_scale` of the products. A vector of zeros gets `q = 0`, `scale = 0` |
| `k32_rope_f32(x, cs, n, head_size, count)` | The rotary embedding in place: vector `p` turns each pair `(x[i], x[i + 1])` by row `p` of `cs`, `head_size` floats of (cos, sin) pairs taken at `i % head_size`: `x[i] * c - x[i + 1] * s`, `x[i] * s + x[i + 1] * c`. `n` and `head_size` are even (`K32_ERR_INVAL` otherwise) |
| `k32_swiglu_f32(x, g, n)` | `x = (x * (1 / (1 + k32_expf(-x)))) * g` over `n` floats, the gate of a SwiGLU feed-forward block |
| `k32_add_f32(x, y, n)` | `x = x + y` over `n` floats, a residual connection |
| `k32_argmax_f32(x, n)` | Returns the index of the first largest of `n` floats (`0` for `n = 0`), a greedy pick from logits |
| `k32_add_f32_i8(x, q, scale, n)` | `x = x + (float)q * scale` over `n` floats, a residual from an int8 map |
| `k32_quantize_i8_static(q, x, inv, n)` | `q = round(x * inv)`, half away from zero, clamped to `-127..127` (`0` for NaN), over `n` floats: quantization at a fixed scale, such as a convolution's input scale |

`k32_conv3x3_i8(out, w, w_scale, bias, in, in_scale, cin, cout, h, w, stride, up, n, y0, y1)` is a 3x3 convolution with padding 1 over `n` int8 maps of `h x w` pixels of `cin` channels (channels innermost, pixel after pixel, map after map), read as their 2x nearest-neighbour upsample when `up` is `1`. Output pixel `(y, x)` takes input pixels `(stride * y + ky - 1, stride * x + kx - 1)` of the `(h << up) x (w << up)` map, zero outside it, for `ky, kx` in `0..2`; the output map's sides are the input's `<< up`, divided by `stride`, rounded up. A call computes output rows `y0 .. y1 - 1` of every map into `out`, `n x (y1 - y0) x wo` pixels of `cout` floats, pixel after pixel: `out[o] = (float)(sum over ky, kx, c of w[o][ky][kx][c] * in[y', x'][c]) * (w_scale[o] * in_scale) + bias[o]`, with `w` a `cout x 9 cin` int8 matrix (row `o` the taps of output channel `o`): the bits of `k32_matvec_i8` over the pixel's patch, then one float add of the bias (`bias` `0`: none). The weights are read once per call, in blocks that fit the cache, so a pod computes as many rows per call as its memory holds. `stride` is `1` or `2`, `up` `0` or `1`, `cin` at most 256 and `y0 <= y1 <= ho`; `K32_ERR_INVAL` otherwise. A metered pod pays for a `cout x 9 cin` matrix per pixel.

### Raster kernels

`k32_raster_columns` and `k32_raster_spans` are the inner loops of a paletted 2.5D software renderer, the class of engine that draws walls as textured vertical columns, floors and ceilings as horizontal spans and sprites as columns of posts, every pixel an 8-bit palette index looked up through a light table. They are kernels in the sense of `k32_conv3x3_i8`: the engine keeps its geometry, visibility and the list of what to draw, and hands the node the per-pixel loops, with the texels in its memory or in a mapped blob (`K32_BLOB_ADDR`), so a pod on a node without PSRAM draws a frame it could not hold. Both draw into a band, `rows` rows of `dst_stride` bytes from frame row `y0`, and skip pixels outside it, so a frame goes band by band through the same records; `k32_display_blit_pal` puts a band on the screen.

| Import | Draws |
| --- | --- |
| `k32_raster_columns(dst, dst_stride, y0, rows, records, n, colormap, translation, centery)` | `n` column records of 24 bytes: `u32 src`, `i32 iscale`, `i32 texturemid`, `i32 scale`, `u16 x`, `u16 index`, `u8 a`, `u8 b`, `u8 light`, `u8 kind`. Kind 0 is a solid column: `src` is a table of `u32` offsets in its own memory and the texels are the 128 bytes at `table[index]`; rows `a .. b` of frame column `x` take texel `((texturemid + (y - centery) * iscale) >> 16) & 127` through row `light` of `colormap` (34 x 256 bytes). Kind 1 walks the posts of column `index` of the patch at `src` (`columnofs`, then posts of `topdelta`, `length`, a pad, the texels, a pad; `0xff` ends them), kind 2 the posts of the column at `table[index] - 3`; a post is a solid column of `texturemid - (topdelta << 16)` from the sprite's top `(centery << 16) - texturemid * scale`, between the clips `a - 2` and `b - 2` (exclusive). A `translation` (256 bytes, `0` for none) maps a texel first, and the index is then not masked. |
| `k32_raster_spans(dst, dst_stride, y0, rows, records, n, colormap)` | `n` span records of 28 bytes: `u32 src`, `i32 xfrac`, `i32 yfrac`, `i32 xstep`, `i32 ystep`, `u16 x1`, `u16 x2`, `u8 y`, `u8 light`, `u16 pad`. Row `y`, columns `x1 .. x2`, take texels of the 64 x 64 tile at `src` (4096 bytes) at a position that starts at `(xfrac, yfrac)` and steps by `(xstep, ystep)` in 6.10 fixed point (the top ten fraction bits of the 16.16 values), through row `light` of `colormap`. |

Every value is an exact integer operation in a fixed order, so a frame drawn on a board, on `kube32-sim` and by a reference loop is the same bytes. The kernels return `K32_ERR_INVAL` for a record they refuse (`x` at or past `dst_stride`, `x2 < x1`, a light row at or past 34, an unknown kind, more than 256 posts), `K32_ERR_NOTSUP` for a blob that is not mapped, and trap (exit code 139, the operand named) on a record whose source lies outside the pod's memory or every open blob; the records before it are drawn. A metered pod pays 64 units a record. [`apps/doom`](https://github.com/arterialist/kube32/tree/main/apps/doom) draws DOOM's view from a draw list with them.

`w` and `w_scale` may also be blob addresses, `K32_BLOB_ADDR(blob, offset)`, and so may `w` of `k32_rmsnorm_f32` and `cs` of `k32_rope_f32`: the node then reads the weights from a [blob](storage.md#blobs) in place, and a model larger than the pod's memory never enters it. A blob that is not mapped makes the call return `K32_ERR_NOTSUP` (`-95`).

`k32_matmul_*` gives the bits of `n` `k32_matvec_*` calls, and reads each row of `w` once for all `n` vectors. A pod that applies one matrix to several vectors, such as a language model that checks several drafted tokens in one pass, thus reads weights that stream from flash once instead of once a vector. Its scales are packed.

On an ESP32-S3 the integer products run on the core's vector instructions, 16 multiply-adds an instruction into a 40-bit accumulator, from weights and vectors at any alignment. Their sums are the exact `int32` values of the scalar loops on other hosts.

Row `r` of `w` starts `row_stride` bytes after row `r - 1`, and scale `r` `scale_stride` bytes after scale `r - 1`. A stride of `0` packs the rows, or the scales. Thus a pod passes one head of an interleaved cache without copying it. Each call returns `K32_OK`, or `K32_ERR_INVAL` (`-22`) for a stride that is not `0` and is below a row's bytes (or `4` for `scale_stride`). `out` must not overlap the other operands, except where the table allows it.

The results are the same bits on every node. Integer sums are exact `int32` values; they wrap beyond that range. Every float step is one IEEE binary32 operation in the order the table shows, sums run from `0` in index order, and the node builds the kernels without fused multiply-adds. `k32_softmax_f32` and `k32_swiglu_f32` compute exp with `k32_expf`, an inline function in `k32_app_abi.h`. A pod that computes exp itself with it gets the node's bits.

The node checks every operand against the pod's linear memory, or a blob address against the blob, before it reads anything. An operand outside the linear memory, or a blob address outside every open blob, traps the call with exit code `139` and a message that names the operand and the import, for example `wasm trap: out of bounds memory access: w of k32_matvec_i8`. A metered pod pays for the work before it runs: 10,000 gas units (the cost of a bulk memory instruction), plus 45 (an arithmetic instruction) per unit of work. A matrix call is `rows x (cols + 1)` units (`n` times that for `k32_matmul_*`; `k32_conv3x3_i8` pays for a `cout x 9 cin` matrix per output pixel), a softmax and a SwiGLU gate 32 per element, a norm and a quantization (`k32_rmsnorm_f32`, `k32_quantize_i8`, `k32_quantize_i8_static`) 4, a rotary embedding 3, `k32_add_f32_i8` 2, `k32_add_f32` and `k32_argmax_f32` 1, an FFT (`k32_fft_q15`) 8 per butterfly (`(n / 2) x log2 n`), and `k32_attention_*` the sum of its two matrix products plus softmax per head and position. A call that its budget does not cover traps with exit code `152` and writes nothing.

---

## Runtime limits and lifecycle

### Limits

| Limit | Value | Behaviour when exceeded |
| --- | --- | --- |
| Request block | 16 KiB (`K32_MAX_REQUEST_BYTES`) | HTTP `413` |
| Event payload | 200 bytes (`K32_MAX_EVENT_BYTES`), topic 1..64 bytes | `k32_event_emit` returns `K32_ERR_INVAL` (`-22`) |
| Published message | 16 KiB (`K32_MAX_MESSAGE_BYTES`) with `k32_publish` | `k32_publish` returns `K32_ERR_INVAL` (`-22`) |
| Response header | name 1..64 bytes, value up to 256 bytes (`K32_MAX_HEADER_BYTES`), up to 8 pending headers | Header is dropped |
| Content type in `k32_resp_begin` | under 128 bytes | Defaults to `application/json` |
| Log line | 512 bytes | Line is dropped |
| `k32_display_text` | 64 bytes | Returns `K32_ERR_FAULT` (`-14`) |
| `k32_tone` | 2000 ms, 100% volume | Clamped |
| IR frame | 512 durations (`K32_RMT_MAX_DURATIONS`); 500 ms sent (`K32_RMT_MAX_FRAME_US`) | `esp32_rmt_send` returns `K32_ERR_INVAL` (`-22`); a longer frame received is dropped and logged |
| IR receive queue | 8 frames (`K32_RMT_RX_QUEUE_FRAMES`), 512 durations (`K32_RMT_RX_QUEUE_DURATIONS`) | Frames are dropped; the next `esp32_rmt_receive` logs the count |
| Files | 96-byte paths (`K32_FS_MAX_PATH`), 4 open per pod (`K32_FS_MAX_FDS`) and per node, 4096 bytes per call (`K32_FS_MAX_IO`) | Returns negative `K32_ERR_*`; see [Storage](storage.md) |
| Execution budget per call | 4,000,000,000 wasm3 gas units (`kDefaultGasBudgetPerCall`) | Call traps with exit code `152` |

### Memory limits

A module declares its linear memory at link time (`--initial-memory` and `--max-memory`, in multiples of 64 KiB). The runtime sets the pod's linear memory limit to `limits.memory` (or `requests.memory`), raised to `esp32.io/psram` if larger.

A memory limit below `64Ki` (such as `2Ki`, `4Ki`, or `16Ki`) caps the backing allocation of the module's first linear-memory page to that byte limit. The module declares 1 page (64 KiB), only the limit is allocated, accesses past the limit trap, and `memory.grow` past the cap fails.

At boot, boards with `>= 8 MiB` PSRAM (such as ESP32-S31) reserve one `4,100 KiB` (`4 MiB + 4 KiB`) pool block, and `< 8 MiB` PSRAM boards reserve one `1,284 KiB` pool block, plus one shared 64 KiB interpreter stack in PSRAM. Boards without PSRAM reserve an `80 KiB` internal RAM pool block (`56 KiB` when free internal SRAM is under 260 KiB, such as ESP32-C3) and a separate shared `28 KiB` interpreter stack at boot. `app_main` (entry-point) pods require a board with PSRAM. On a board without PSRAM, all pod calls run one at a time on the shared stack. On a board with PSRAM, two [pod workers](architecture/wasm-runtime.md#pod-workers), one per core, tick pods and deliver their events on their own 68 KiB stacks, so two busy pods run at the same time without contending on the shared stack. Every pod allocation (wasm3 runtime, compiled code, linear memory, and the module's bytes when the image is not embedded) comes from the pool block first. When the block is full, a board without PSRAM falls back to the general heap and leaves 24 KiB of it for the system. A board with PSRAM falls back to PSRAM and leaves a system reserve of `192 KiB` on a 2 MiB control plane (`64 KiB` on a worker), or `2 MiB` on a `>= 8 MiB` PSRAM control plane (`1 MiB` on a worker). It never gives pods internal RAM. A linear memory of at least half the block takes the block's start whole, and other allocations fill the block from its end down. While a pod with such a memory loads, its runtime and module go outside the block. Node allocatable `memory` is what pods can be given with no pod running: the block (minus worker stacks carved from it), plus on a board with PSRAM the PSRAM above the reserve. On a board with PSRAM, allocatable `esp32.io/psram` is the same figure. The scheduler counts each pod's requests plus its Pod Overhead (the runtime's memory beyond the linear memory, with the module's bytes for an inline image), and a pod without a memory request as one 64 KiB page. The kubelet rejects any pod whose estimate does not fit and names the reserves in the message. `kubectl top pod` reports every byte a pod holds ([memory figures](hardware-spec.md#node-and-pod-memory-figures)).

The wasm3 value stack holds the frames of the calls in flight. By default, the runtime sizes it from the compiled module's heaviest call chain, with indirect calls reaching every function of their type. It is at most 4 KiB for pods with up to 64 KiB of linear memory and 16 KiB for larger pods. A module that recurses gets that maximum. Set `metadata.annotations["kube32.io/wasm-stack"]` (`512` to `64Ki`) to set the per-pod wasm3 value stack size instead. Exhausting the stack traps with exit code `139` and the message `the module's stack of <N> bytes is exhausted (raise it with the annotation kube32.io/wasm-stack)`. The shadow stack for C and Rust locals lives inside linear memory (`-z stack-size`, 16 KiB by default in `kube32 build`).

wasm3 on the ESP32-S3 also uses the native stack. The compiler makes no tail calls. Thus each Wasm instruction that a call executes keeps a native frame of 48 to 64 bytes until its function returns. On a board without PSRAM, a call gets about 21.9 KB of the 28 KiB interpreter stack. A long sequence of instructions in one function can use all of it. The call then traps with `stack overflow (native stack: ...)`. Build pods with `-Oz`, not `-O2`, because `-O2` puts helpers inside their callers. Put long computations in separate functions (`__attribute__((noinline))` in C). [Benchmarks](benchmarks.md#native-stack) has two measured cases.

### Execution budget

Every host-initiated call (`k32_init`, `k32_alloc`, `k32_handle`, `k32_tick`, `k32_event`) gets a fresh wasm3 gas budget, defaulting to `4,000,000,000` units. The [linear algebra](#linear-algebra) imports charge the budget for their work. Override it with the pod annotation `kube32.io/execution-budget: "<units>"` or disable metering with `"off"` (or `"0"`). With metering disabled, a call can use the CPU until it returns or the kubelet stops the Pod. Loops and calls still check for a stop request.

### Floating point

`f32` and `f64` operations round to nearest, ties to even, on every node, as Wasm requires, and every call into a pod begins in that rounding mode. A module computes the same bits on every node, apart from the payload bits of NaN results: two copies of a simulation on different boards, or one that [moves](#moving-to-another-node) between them, keep identical state. [Wasm runtime](architecture/wasm-runtime.md#floating-point) describes how the boards keep the rounding mode of each task.

### Restart policy and exit codes

Pods support `restartPolicy: Always`, `OnFailure`, and `Never`. Failed or restarting containers back off starting at 10 s, doubling on each crash up to 5 minutes (`CrashLoopBackOff`), and reset the back-off after 10 minutes of running. Container status records `lastState`, `restartCount`, and `BackOff` events. Blocking host calls (sleep, channel receive, tone, HTTP call) abort early when the kubelet stops a container, and deleting a pod reclaims its memory.

| Exit code | Reason | Cause |
| --- | --- | --- |
| Return value of `app_main` / `main` (`0` for `_start`) | `Completed` (when `0`) or `Error` | Entry point returned |
| `128` | `StartError` | Container failed to deploy or start (bad Wasm, `k32_init` or `k32_restored` non-zero, no thread stack) |
| `128` | `RestoreError` | The pod's snapshot (`kube32.io/restore-from`) could not be restored. The pod is `Failed` and the kubelet does not restart it. The Checkpoint controller puts a moved pod back on its source node and replaces any other pod, which then starts afresh ([Pod migration](migration.md#moves)) |
| `132` | `Error` | Unsupported instruction (`SIGILL`) |
| `134` | `Error` | `unreachable` or abort (`SIGABRT`) |
| `135` | `Error` | Unaligned atomic operation (`SIGBUS`) |
| `136` | `Error` | Integer division by zero, integer overflow, or invalid conversion (`SIGFPE`) |
| `137` | `OOMKilled` | Runtime allocation failed, memory limit exceeded, or abort after `memory.grow` was refused at the pod limit |
| `137` | `Error` | Stopped by the kubelet (`SIGKILL`) |
| `139` | `Error` | Out-of-bounds memory or table access, an exhausted operand stack (`the module's stack of <N> bytes is exhausted (raise it with the annotation kube32.io/wasm-stack)`), a native stack overflow (`stack overflow (native stack: <N> bytes when the call began, on the shared interpreter stack)`), null reference, or indirect call type mismatch (`SIGSEGV`) |
| `152` | `Error` | Call exhausted its `kube32.io/execution-budget` (`SIGXCPU`) |

---

### Moving to another node

A request pod can move to another node and continue there with its state ([Pod migration](migration.md)). The move happens between two calls, after the call in progress returns. These parts of the pod move with it:

* linear memory, its size included, and every mutable global,
* tables, also entries set with `table.set` or added with `table.grow`,
* the clock: `k32_time_ms`, `esp32_get_time_us` and the `k32_tick` argument continue from their value at the snapshot,
* channels opened with `kube32_channel_open`, under the same handles,
* events that arrived while the pod was frozen.

Environment, event topics, tick interval, bundle files and limits come from the pod spec, as at any start. Messages queued in an open channel and the state of `k32_random` do not move.

On the new node the runtime calls the optional export `k32_restored` once, instead of `k32_init`:

```c
static char host[32];         /* in linear memory: it moves with the pod */
static int32_t host_len;

K32_EXPORT("k32_restored") int32_t k32_restored(void) {
    host_len = k32_env_get("HOSTNAME", 8, host, sizeof host);   /* the new pod may have another name */
    return 0;
}
```

Refresh there what depends on the node. A non-zero result fails the container with `StartError`, as from `k32_init`.

The node refuses to move a pod in these cases, and names each one:

| The pod | Blocker |
| --- | --- |
| exports `_start`, `app_main` or `main` | `entry point _start runs on its own thread` |
| requests or limits `hardware.kube32.io/*` (other than `ipc`) or `esp32.io/*`, except the on-board device grants of a pod that [follows its hardware](#following-hardware) | `grant esp32.io/gpio-4` |
| adds `DISPLAY` (`TFT_DISPLAY`), `KEYBOARD`, `SPEAKER` (`AUDIO`), `SD` (`SD_CARD`), or `CHIP_TEMP` in `securityContext.capabilities`, except the device capabilities of a pod that [follows its hardware](#following-hardware) (`SD` / `SD_CARD` still block) | `grant capability DISPLAY` |
| has the annotation `kube32.io/i2c-device` | `grant kube32.io/i2c-device` |
| mounts a `persistentVolumeClaim` or `kube32.io/sd` volume | `volume claim notes on node storage` |
| has the annotation `kube32.io/migration: Never` | `annotation kube32.io/migration: Never` |
| keeps a `k32_fs` file open between calls | `open file notes.txt (descriptor 0)` |
| is in a call that does not return within the timeout | `call k32_handle still running after 10000 ms` |

To write a pod that moves, keep its state in linear memory and globals, close files before a call returns, and leave hardware to a driver pod that it reaches through a Service or channel events.

### Following hardware

A job whose steps use different on-board devices can go to each device instead ([Hardware-following pods](migration.md#hardware-following-pods)). Give the pod the annotations `kube32.io/migration: Auto` and `kube32.io/placement: hardware`, list in its manifest every device it uses over its life, and call `k32_need` with the devices of the current step:

```c
static int32_t step;   /* in linear memory: it moves with the pod */

K32_EXPORT("k32_tick") int32_t k32_tick(uint32_t now) {
    if (step == 2) {
        const int32_t rc = k32_need("tft-display,keyboard", 20);
        if (rc == K32_NEED_MOVING) return 0;   /* the control plane moves the pod; k32_restored runs there */
        if (rc < 0) return 0;                  /* K32_ERR_PERM: not in the manifest */
        /* this node has the display and the keyboard: draw, read keys */
    }
    return 0;
}
```

`k32_need` takes resource names (`hardware.kube32.io/speaker`), the part after `hardware.kube32.io/` (`speaker`) or capability names (`SPEAKER`, `TFT_DISPLAY`, `AUDIO`, `MIC`), comma-separated, and an empty list for a step without hardware. It returns at once: `0` when the pod holds every named grant on this node, `K32_NEED_MOVING` (`1`) when the node lacks one and the pod moves, `K32_ERR_PERM` for a device the manifest does not list, `K32_ERR_NODEV` when the node lacks one and the pod does not follow its hardware, and `K32_ERR_INVAL` for any other name. The node records each change of the need, so call it on every tick of a step. Hardware state stays behind: turn the LED off and let sounds end before the next step, and set the hardware up again in `k32_restored`. `apps/checkin` is a job built this way.

---

## Starting a project

`kube32 new` creates an app project in a new directory, ready for `kube32 build`:

```
$ kube32 new hello --lang c
created hello (C): Makefile, main.c, include/runtime/k32_app_abi.h, .gitignore
next: kube32 build hello
      kube32 deploy hello/build/hello.wasm
```

The `Makefile` of a C project compiles every `.c` file with `clang --target=wasm32 -Oz` against its copy of `runtime/k32_app_abi.h` in `include/`, and links `build/<name>.wasm` with `wasm-ld`, or with `rust-lld` from a Rust toolchain. `make MEMORY=131072 STACK=32768` changes the linear memory and the shadow stack. `main.c` is a request pod that answers each request with its request line.

`kube32 new <dir> --lang rust` creates a crate with the [counter example](#request-pod) in `src/lib.rs`, a dependency on the `kube32-sdk` crate of the same release, and the link flags for `cargo build --release --target wasm32-unknown-unknown` in `.cargo/config.toml`. `--sdk-path <dir>` makes it depend on a local `kube32-sdk` crate instead.

---

## Rust

`sdk/rust` is a Cargo workspace containing the `#![no_std]` crate `kube32-sdk` and two example pods (`sdk/rust/examples/counter` and `sdk/rust/examples/notes`).

| Feature of `kube32-sdk` | Provides |
| --- | --- |
| `panic-handler` (default) | `#[panic_handler]` that logs through `k32_log` and traps |
| `hardware` | `hardware::{display_text, display_rect, display_bar, display_blit, display_blit_pal, key_read, tone, led_set, chip_temp_milli_c, need, rgb565, rmt_send, rmt_receive}` |
| `fs` | `fs::{File, list, remove}` over `k32_fs_*` |
| `linalg` | `linalg::{matvec_i8, matvec_i4, matmul_i8, matmul_i4, matvec_f32_i8, vecmat_f32_i8, softmax_f32, rmsnorm_f32, rmsnorm_f32_in_place, quantize_i8, rope_f32, swiglu_f32, add_f32, argmax_f32, expf}` |

### Request pod

`kube32_app!` exports the request entry points (`alloc`, `init`, `restored`, `handle`, `tick`, `event`, in that order) and reserves the static `k32_alloc` buffer (default `16 KiB + 512`). From `sdk/rust/examples/counter/src/lib.rs`:

```rust
#![no_std]

use core::sync::atomic::{AtomicU64, Ordering::Relaxed};
use kube32_sdk::{emit, kube32_app, parse_u32, Buf, Error, Request, Response};

static COUNTER: AtomicU64 = AtomicU64::new(0);

fn handle(req: &Request) -> i32 {
    match (req.method, req.path) {
        ("POST", "/inc") => {
            let by = req.query_param("by").and_then(parse_u32).unwrap_or(1);
            let value = COUNTER.load(Relaxed) + by as u64;
            COUNTER.store(value, Relaxed);

            let mut ev = Buf::<64>::new(); // event payloads are at most 200 bytes
            ev.push_str("{\"type\":\"counter\",\"value\":").push_u64(value).push_str("}");
            let outcome = match emit("counter.events", ev.as_bytes()) {
                Ok(_) => "sent",
                Err(Error::Permission) => "denied", // no hardware.kube32.io/ipc grant
                Err(_) => "failed",
            };

            let mut resp = Response::json(200);
            resp.write_str("{\"counter\":").write_u64(value)
                .write_str(",\"event\":\"").write_str(outcome).write_str("\"}");
            resp.end()
        }
        _ => {
            let mut resp = Response::json(404);
            resp.write_str("{\"error\":\"not_found\"}");
            resp.end()
        }
    }
}

kube32_app! {
    handle: handle,
}
```

### Entry-point pod

`kube32_main!` exports `app_main`:

```rust
#![no_std]

use kube32_sdk::hardware::{display_rect, display_text, key_read, rgb565, tone};
use kube32_sdk::{delay_ms, kube32_main, log, Buf, Error};

fn main_loop() -> i32 {
    let white = rgb565(255, 255, 255);
    let black = rgb565(0, 0, 0);
    if let Err(Error::Permission) = display_rect(0, 0, 240, 135, black) {
        log("blink: no display grant");
        return 1; // returning from app_main ends the container
    }
    let _ = tone(880, 50, 30);
    for i in 0..5u64 {
        let mut line = Buf::<32>::new();
        line.push_str("tick ").push_u64(i);
        let _ = display_text(8, 8, line.as_str(), white, black);
        if let Ok(Some(k)) = key_read() {
            let mut msg = Buf::<16>::new();
            msg.push_str("key ").push_u64(k as u64);
            log(msg.as_str());
        }
        delay_ms(200);
    }
    log("blink: done");
    0
}

kube32_main!(main_loop);
```

### Building Rust pods

Install the target with `rustup target add wasm32-unknown-unknown` and build with `kube32 build`:

```
$ kube32 build sdk/rust/examples/counter
building <repo>/sdk/rust/examples/counter (rust)
sdk/rust/examples/counter/build/counter.wasm: 6,400 bytes (code 5,289, data 691)
kind: request pod (k32_handle)
exports (8): k32_alloc, k32_event, k32_handle, k32_init, k32_tick, __data_end [global], __heap_base [global], memory [memory]
imports (8): k32_env_get, k32_event_emit, k32_log, k32_resp_begin, k32_resp_end, k32_resp_header, k32_resp_write, k32_time_ms
memory: 1 page = 65,536 bytes (64Ki), max 1 page
features beyond MVP: bulk-memory (memory.copy x1, memory.fill x6); sign-ext (i32.extend8_s x1)
hardware: ipc  (manifest resources: hardware.kube32.io/ipc)
ok
```

Pass `--memory 128Ki --stack 32Ki` to change the linear memory and shadow stack sizes. A crate outside the workspace needs `crate-type = ["cdylib"]` and a dependency on `kube32-sdk`.

---

## C

A C pod includes `runtime/k32_app_abi.h` and marks exports with `K32_EXPORT`:

```c
/* hello-c: the smallest useful request pod in C. */
#include "runtime/k32_app_abi.h"

#define LIT(s) (s), (uint32_t)(sizeof(s) - 1)

static unsigned char request_buf[K32_MAX_REQUEST_BYTES + 512];
static uint32_t hits;

/* The host copies each request block here before calling k32_handle. */
K32_EXPORT("k32_alloc") uint32_t k32_alloc(uint32_t size) {
    return size <= sizeof request_buf ? (uint32_t)(uintptr_t)request_buf : 0;
}

K32_EXPORT("k32_handle") int32_t k32_handle(uint32_t ptr, uint32_t len) {
    const char* req = (const char*)(uintptr_t)ptr;   /* "GET /path?query\n..." */
    uint32_t line = 0;
    while (line < len && req[line] != '\n') line++;

    char num[10], tmp[10];
    uint32_t v = ++hits, n = 0, t = 0;
    do { tmp[t++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (t) num[n++] = tmp[--t];

    k32_resp_begin(200, LIT("text/plain"));
    k32_resp_write(LIT("hello from C, request "));
    k32_resp_write(num, n);
    k32_resp_write(LIT(": "));
    k32_resp_write(req, line);
    k32_resp_write(LIT("\n"));
    k32_resp_end();
    return 200;
}
```

`kube32 build` compiles `.c` files with `clang --target=wasm32 -O2 -nostdlib -ffreestanding -fno-exceptions -mcpu=mvp -msign-ext -mbulk-memory` and links them with `rust-lld` or `wasm-ld`. If the directory contains a `Makefile`, `kube32 build` runs `make -C <dir>` (pass `--artifact <path>` when the output `.wasm` cannot be inferred from `make -n -B`). See `apps/echo`, `apps/sdnote`, `apps/i2cscan`, `apps/irremote`, `apps/tessera`, and `apps/llm-pipeline` for complete C pods.

---

## AssemblyScript

Install `assemblyscript` in the project directory (`npm install --save-dev assemblyscript`), add `asconfig.json` with `{"entries": ["assembly/index.ts"]}`, and declare host imports with `@external("env", ...)`:

```ts
// hello-as: a request pod in AssemblyScript. Nothing here allocates: the
// stub runtime never frees, so a pod that allocated per request would run
// out of its 64 KiB. Text goes out through one static buffer.

@external("env", "k32_resp_begin") declare function k32_resp_begin(status: i32, ctype: usize, ctypeLen: u32): void;
@external("env", "k32_resp_write") declare function k32_resp_write(data: usize, len: u32): i32;
@external("env", "k32_resp_end") declare function k32_resp_end(): void;
@external("env", "k32_log") declare function k32_log(msg: usize, len: u32): void;

const REQUEST_BUF: usize = memory.data(16 * 1024 + 512); // K32_MAX_REQUEST_BYTES plus room for an event
const OUT: usize = memory.data(256);
let hits: u32 = 0;

// ASCII literals only: at most 256 bytes per call.
function ascii(s: string): u32 {
  return <u32>String.UTF8.encodeUnsafe(changetype<usize>(s), s.length, OUT);
}

function writeStr(s: string): void {
  k32_resp_write(OUT, ascii(s));
}

function writeU32(v: u32): void {
  let n: u32 = 0;
  let tmp: u32 = v;
  do { n++; tmp /= 10; } while (tmp != 0);
  for (let i: u32 = n; i > 0; i--) {
    store<u8>(OUT + i - 1, 48 + v % 10);
    v /= 10;
  }
  k32_resp_write(OUT, n);
}

export function k32_init(): i32 {
  k32_log(OUT, ascii("hello-as: init"));
  return 0;
}

export function k32_alloc(size: u32): u32 {
  return size <= 16 * 1024 + 512 ? <u32>REQUEST_BUF : 0;
}

export function k32_handle(ptr: u32, len: u32): i32 {
  // The request line ends at the first '\n': "GET /path?query"
  let line: u32 = 0;
  while (line < len && load<u8>(ptr + line) != 10) line++;
  hits++;
  k32_resp_begin(200, OUT, ascii("text/plain"));
  writeStr("hello from AssemblyScript, request ");
  writeU32(hits);
  writeStr(": ");
  k32_resp_write(ptr, line);
  writeStr("\n");
  k32_resp_end();
  return 200;
}
```

`kube32 build` invokes `asc` with `--runtime stub --noAssert --use abort= -O3z` so `abort` compiles to a trap instead of importing `env.abort`.

---

## Checking a module

`kube32 check` validates a `.wasm` binary against the runtime:

* Imports must be functions from `env` with signatures the host links.
* Exports (`k32_init`, `k32_restored`, `k32_alloc`, `k32_handle`, `k32_tick`, `k32_event`, `_start`, `app_main`, `main`) must match the host's signatures, and `k32_handle` or `k32_event` requires `k32_alloc`.
* Linear memory 0 must be defined by the module (not imported), 32-bit, and within `--memory` when given.
* Instructions must belong to the opcode set enabled in this wasm3 build.

```
$ kube32 check images/tessera-core.wasm --memory 64Ki
images/tessera-core.wasm: 76,228 bytes (code 64,133, data 9,313)
kind: request pod (k32_handle)
exports (6): k32_alloc, k32_event, k32_handle, k32_init, k32_tick, memory [memory]
imports (10): k32_env_get, k32_event_emit, k32_log, k32_mem_stats, k32_random, k32_resp_begin, k32_resp_end, k32_resp_header, k32_resp_write, k32_time_ms
memory: 20 pages = 1,310,720 bytes (1280Ki), max 20 pages
features beyond MVP: sign-ext (i32.extend16_s x1)
hardware: ipc  (manifest resources: hardware.kube32.io/ipc)
error: memory: the module declares 1280Ki (20 pages) of linear memory but the limit is 64Ki
FAILED (1 error)
```

| Accepted features (beyond MVP + float) | Rejected features |
| --- | --- |
| sign extension, saturating float-to-int, bulk memory, reference types, tail calls, multi-value, extended constant expressions, wide arithmetic, atomics, multiple memories | SIMD (`0xFD`, `v128`), exception handling (`throw`, `throw_ref`, `try_table`, tag sections), typed function references (`call_ref`, `return_call_ref`, `br_on_null`), GC types, 64-bit memory 0, imported memories and tables |

Exit codes of `kube32`: `0` ok, `1` input or toolchain error, `2` usage error, `3` ABI check failed, `4` `kubectl` failed, `5` pod already exists on `deploy`.

---

## Deploying pods

The kubelet resolves `spec.containers[0].image` in this order:

1. `wasm://blob/<name>` parses the module in place from the node's flash [blob store](storage.md#blobs): the module's bytes take no pod memory.
2. `wasm://sd/<name>[:<tag>]` reads `<card>/kube32/images/<name>[-<tag>].wasm` (up to 256 KiB without PSRAM, 2 MiB with PSRAM).
3. `wasm://embedded/<name>` and `embedded/<name>` look up a module in firmware. A SHA-256 pin must match. Legacy names use the last path component before `:`. `wasm://inline/` and `inline/` skip the registry.
4. Otherwise, a pod with `kube32.io/wasm-sha256` gets the module the API server keeps under that digest (an inline image, below), from `GET /apis/kube32.io/v1/images/<sha256>`. The kubelet checks the bytes against the digest.

### Inline image (`kube32 deploy`)

`kube32 deploy` checks the module, embeds it in `kube32.io/wasm-base64`, and creates the Pod with `kubectl create`:

```
$ kube32 deploy sdk/rust/examples/counter/build/counter.wasm --node esp32-node-01 --env GREETING=hello
pod/counter created
deployed default/counter: 6,400 bytes inline, 64Ki linear memory, hardware: ipc
```

The API server keeps the module apart from the Pod. It decodes `kube32.io/wasm-base64` as the request arrives, stores the module in the object store under its SHA-256, and stores the Pod with `kube32.io/wasm-sha256` and `kube32.io/wasm-size` in place of the annotation:

```
$ kubectl get pod counter -o jsonpath='{.metadata.annotations}'
{"kube32.io/wasm-sha256":"3f1c...","kube32.io/wasm-size":"6400"}
```

Thus the Pod object stays small in lists, watches and the controllers' passes, whatever the module's size. The same applies to the pod template of a Deployment, DaemonSet or Job, whose pods all share one stored module. Manifests with `kube32.io/wasm-base64` work with `kubectl create`, `apply`, `replace` and `patch`. In `kubectl.kubernetes.io/last-applied-configuration`, the module is replaced by `sha256:<digest>`, so each `kubectl apply` sends the module again and finds it stored. A value that is not base64 is refused with `422 Invalid`. The module is deleted with the last object that refers to it.

With a flash journal, the control plane keeps the module's bytes on flash, where they take no RAM. They count against the journal's capacity (about 480 KB on a board without a card). On the node that runs the pod, the kubelet reads them into pod memory: they count in the pod's Pod Overhead and in `kubectl top pod`.

Key flags for `kube32 deploy`:

* `--replace`: deletes an existing pod of the same name (`kubectl delete pod <name> --wait=true`) before creating the new one. The kubelet does not restart a running pod when its manifest changes in place.
* `--memory <qty>` and `--psram <qty>`: set `requests.memory`, `limits.memory`, and `esp32.io/psram`.
* `--hardware <list>`: comma-separated list of `ipc,display,keyboard,speaker,microphone,touch,led,sd,service-call,chip-temp,camera,interact,imu,motor` or `none` (default: inferred from the module's imports).
* `--sd-claim <claim>`: volume claim name when `sd` is used (default: pod name).
* `--image <wasm://...>`: references an SD or embedded image instead of attaching `kube32.io/wasm-base64`.
* `--dry-run`: prints the generated Pod YAML without calling `kubectl`.

### SD card image (`kube32 sd-push` / `push`)

Copy a module onto a mounted card with `sd-push`, or upload it over the network through the node proxy (`/api/v1/nodes/<node>/proxy/storage/<path>`) with `kube32 push`:

```
$ kube32 sd-push sdk/rust/examples/notes/build/notes.wasm --to $SIM/sdcard
copied $SIM/sdcard/kube32/images/notes.wasm (4,500 bytes)
image: wasm://sd/notes
$ kube32 deploy sdk/rust/examples/notes/build/notes.wasm --image wasm://sd/notes --node esp32-node-02
```

See [Storage and volumes](storage.md) for volume and image layout.

### Blob image (`wasm://blob/<name>`)

A module too large to hold in pod memory next to its own linear memory goes into the node's flash blob store and runs from there: upload it as a blob (`kubectl replace --raw "/api/v1/nodes/<node>/proxy/blobs/<name>?size=<bytes>" -f module.wasm`, see [Blobs](storage.md#blobs)) and name it as the image, `wasm://blob/<name>`. The kubelet opens the blob, parses and compiles the module in place from the mapped flash region and keeps the blob open for the pod's lifetime, so its bytes count neither in the pod's memory nor in the API server's Pod Overhead (`kube32 deploy --image wasm://blob/<name> module.wasm` still writes `kube32.io/wasm-size`, from which the overhead estimates the compiled code). A blob replaced or removed while the pod runs keeps its old bytes for that pod; the next start reads the new blob, or fails with `ErrImagePull` when it is gone. A blob image lives in the flash store only (a card blob is not mapped), and a firmware update erases the flash blobs: upload the module again before the pod restarts. While such a pod runs it holds the passive app slot, so staging a firmware image is refused until it stops.

### Embedded image (`kube32 embed`)

Copy a checked module into `images/<name>.wasm` for the next firmware or simulator build:

```
$ kube32 embed sdk/rust/examples/counter/build/counter.wasm
embedded <repo>/images/counter.wasm (6,400 bytes)
image: wasm://embedded/counter:v1
```

Rebuild the firmware with `pio run -e esp32s3`, or reconfigure and build the host simulator with `cmake -S . -B build && cmake --build build`. Include `counter` if you [select modules at build time](firmware-updates.md#choose-the-modules-on-a-board). To run the same bytes across boards with different firmware, [pin the module by digest](architecture/scheduler.md#place-pods-by-embedded-image).

---

## Manifest fields and annotations

### Pod spec fields

| Field | Meaning |
| --- | --- |
| `spec.containers[0].image` | `wasm://blob/<name>`, `wasm://sd/<name>[:<tag>]`, `wasm://embedded/<name>`, or `wasm://inline/<name>-<digest>` |
| `spec.nodeName`, `spec.nodeSelector` | Pins or selects nodes (such as `node-role.kubernetes.io/control-plane` or `kube32.io/board: cardputer`) |
| `spec.restartPolicy` | `Always` (default), `OnFailure`, or `Never` |
| `spec.hostname` | The default `HOSTNAME` seen by the module. Falls back to the Pod name. An explicit `env` or `envFrom` can override it. |
| `startupProbe`, `readinessProbe`, `livenessProbe` on the container | [HTTP GET checks](architecture/wasm-runtime.md#pod-health-checks) on the request Pod's `k32_handle`. |
| `spec.containers[0].env`, `envFrom` | Literal values, `valueFrom` (`configMapKeyRef`, `secretKeyRef`, `fieldRef`), `envFrom` with `prefix`, `$(VAR)` expansion, and `<SVC>_SERVICE_HOST` / `_PORT` links (unless `enableServiceLinks: false`). Missing refs hold the pod in `CreateContainerConfigError`. |
| `resources.requests.memory`, `limits.memory` | Scheduler heap accounting and Wasm linear memory limit (supports sub-page limits below `64Ki`) |
| `resources.requests["esp32.io/psram"]` | Places the Wasm sandbox in PSRAM and raises the sandbox size to `max(memory, psram)` |
| `resources.requests["hardware.kube32.io/*"]` | Grants `ipc`, `tft-display`, `keyboard`, `speaker`, `microphone`, `touch`, `led`, `sd`, `chip-temp`, `camera`, `interact`, `imu`, `motor` |
| `resources.requests["esp32.io/*"]` | Claims `gpio-<N>`, `gpio-input-<N>`, `gpio`, `adc`, `adc1-channel-<0..9>`, `i2c`, `i2c-bus-<N>`, `uart`, `uart-<N>`, `rmt-tx`, `rmt-rx` |
| `securityContext.capabilities.add` | Grants `CHANNEL_IPC` (`IPC`), `DISPLAY` (`TFT_DISPLAY`), `KEYBOARD`, `SPEAKER` (`AUDIO`), `MICROPHONE` (`MIC`), `TOUCH`, `LED`, `SD` (`SD_CARD`), `SERVICE_CALL`, `CHIP_TEMP`, `CAMERA`, `INTERACT`, `IMU`, `MOTOR` |
| `spec.volumes[].persistentVolumeClaim.claimName` | With `volumeMounts`, binds a [local PVC](storage.md#bind-a-claim-to-a-board) to a board. Omitting the mount uses an [inline directory](storage.md#inline-directories). `kube32.io/sd: {claim: ...}` requires a card. |
| `ports[].containerPort` | Target port named by Services (`7000` is the node's pod HTTP server port) |

### Annotations

| Annotation | Target | Meaning |
| --- | --- | --- |
| `kube32.io/wasm-base64` | Pod, pod template | Base64-encoded `.wasm` module used when the image is not on SD or embedded. The API server stores the module and replaces this annotation with the two below |
| `kube32.io/wasm-sha256`, `kube32.io/wasm-size` | Pod, pod template | Module digest and byte size. For an inline image the API server sets them, and the kubelet reads the module by the digest |
| `kube32.io/execution-budget` | Pod | Per-call wasm3 gas limit (`<units>` or `"off"`, default `4000000000`) |
| `kube32.io/wasm-stack` | Pod | Per-pod wasm3 value stack size (`512` to `64Ki`; default: what the module's calls need, at most `4Ki` for pods up to `64Ki` of linear memory) |
| `kube32.io/event-topics` | Pod | Comma-separated channel topics delivered to the pod's `k32_event` export |
| `kube32.io/blobs` | Pod | Comma-separated names of the node's [blobs](storage.md#blobs) that `k32_blob_open` may open |
| `kube32.io/tick-interval` | Pod | Period of the pod's `k32_tick`: `"250ms"`, `"2s"`, or an integer in milliseconds, from 50 ms to 1 h (default 1 s) |
| `kube32.io/core` | Pod | The core whose [pod worker](architecture/wasm-runtime.md#pod-workers) ticks the pod and delivers its events: `"0"`, `"1"`, or `"auto"` (default: placed by load) |
| `kube32.io/ipc` | Pod | `"true"` grants `CHANNEL_IPC` alongside `hardware.kube32.io/ipc` |
| `kube32.io/migration` | Pod | `"Auto"` or `"Never"` controls automatic pod migration ([Pod migration](migration.md)) |
| `kube32.io/checkpoint-interval` | Pod | Periodic checkpoint period (e.g., `"60s"`) for automatic recovery on node loss |
| `kube32.io/restore-from` | Pod | A Checkpoint in the pod's namespace: the container starts from its snapshot instead of `k32_init` ([Pod migration](migration.md#kubelet-endpoints)) |
| `kube32.io/placement` | Pod | With `kube32.io/migration: Auto`: `fastest` runs the pod on the fastest node, `hardware` on a node with what its current step needs ([Following hardware](#following-hardware)) |
| `kube32.io/needs` | Pod | The devices a hardware-following pod's current step needs, resource names comma-separated. Its kubelet writes it from `k32_need`; set in a manifest, it places the first step |
| `kube32.io/prefer-nodes` | Pod | Nodes the scheduler prefers among those that fit, best first: node names or `<label>=<value>`, comma-separated |
| `kube32.io/i2c-device` | Pod | Claims one shared I2C address (`"bus=<n>,addr=0x<hh>[,mux=0x<hh>:<channel>]"`) |
| `kube32.io/i2c-bus-<N>` | Pod | Bus pins and speed, e.g. `"sda=8,scl=9,hz=100000"` |
| `kube32.io/uart-<N>` | Pod | UART pins and baud rate, e.g. `"tx=17,rx=18,baud=115200"` |
| `kube32.io/rmt-tx` | Pod | IR transmit pin and carrier, e.g. `"pin=2,carrier=38000,duty=33"` (`carrier=0`: no carrier) |
| `kube32.io/rmt-rx` | Pod | IR receive pin, mark level, and end-of-frame gap, e.g. `"pin=1,active=low,idle_us=12000"` |
| `kube32.io/event-stream` | Ingress | Serves SSE streams of channel topics: `"<path>=<topic>[,<topic>...][;<path>=...]"` |
| `kube32.io/cluster-telemetry` | Ingress | Serves cluster telemetry JSON at `<path>` |
| `kube32.io/stats-topic` | Ingress | Publishes `{"t":"stats","ingress":"<ns>/<name>","rps":N,"viewers":N}` every second on `<topic>` |

---

## Running on the host simulator

Build and start `kube32-sim` in standalone mode (API server, Ingress controller, and simulated nodes `esp32-node-01` and `esp32-node-02` in one process):

```
$ cmake --build build -j8
$ export SIM=/some/scratch/dir
$ KUBE32_SD_ROOT=$SIM/sdcard ./build/kube32-sim --role standalone --port 16443 --ingress-port 18080 --pod-port 17000 --ipc-port 17400 --data-dir $SIM/data
```

Point `kubectl` at `http://127.0.0.1:16443` and apply a Pod, Service, and Ingress (such as `examples/echo.yaml`), or deploy a module with `kube32 deploy`. Reach request pods in two ways:

* Directly through the pod HTTP server (`--pod-port 17000`) with the `X-Kube32-Pod: <namespace>/<name>` header:

```
$ curl -s -H 'X-Kube32-Pod: default/counter' 'http://127.0.0.1:17000/inc?by=5' -X POST
{"counter":5,"event":"sent"}
```

* Through the Ingress controller (`--ingress-port 18080`), which routes requests according to `networking.k8s.io/v1` Ingress rules and serves SSE streams configured with `kube32.io/event-stream` (see [Networking](networking.md)):

```
$ kubectl --server=http://127.0.0.1:16443 apply -f examples/echo.yaml
$ curl -s -X POST http://127.0.0.1:18080/echo/hello
$ curl -sN http://127.0.0.1:18080/echo/events
```
