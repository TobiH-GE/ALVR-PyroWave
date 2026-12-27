# Patches to PyroWave

`build_windows.ps1` applies every `*.patch` here, in name order, to PyroWave at the pinned
commit (`89f7e47d4abbf650c91fae766728af866c5e32a0`) before building its DLL. They only touch
the encoder's C API; the bitstream is unchanged, so the client's Metal decoder needs nothing.

- `0001-reuse-encoder-readback-buffers.patch`: `pyrowave_encoder_encode_gpu_synchronous_inner`
  created four buffers per frame (bitstream and block metadata, each as a GPU buffer and a
  host readback copy, the bitstream ones the size of the frame limit). On Windows/NVIDIA that
  showed up as ~1.8 ms of CPU in the encode call ("encode submit" in the streamer's timing log)
  and, because the bitstream was read from freshly mapped memory every frame, as ~2-3 ms for
  the packetizer's pass over it ("packetize"). The buffers are now kept and reused while their
  size stays the same; the previous frame's fence is waited for first (it already is, in the
  synchronous use the streamer makes of it).
- `0002-encoder-gpu-occupancy-timestamps.patch`: two more GPU timestamp intervals in the scaled
  encode, reported with the existing per-pass ones: "encode total" (from the first command of the
  encode, i.e. once the queue has waited for D3D11's fence, to the end of the readback copy: the
  GPU time the encode occupies, gaps between passes included) and "readback copy". The streamer
  turns them into a "PyroWave GPU share" log line.

- `0003-readback-copy-on-transfer-queue.patch` and `.granite.patch`: the readback copy of the
  bitstream to host memory (the whole ~4 MB buffer at 4 bpp) took 0.6-0.7 ms of the encode's
  ~1.0 ms GPU time in run 20, twice all compute passes together, on the compute queue. It now runs
  on a transfer queue of its own (the DMA engine) when the GPU has one: the compute submission
  signals a semaphore, the transfer queue waits for it, copies and signals the fence
  `get_mapped_raw_bitstream` waits for; the input image goes back to D3D11 right after the compute
  part. Granite used to put the transfer queue on the compute queue whenever a high priority compute
  queue was requested (our default, "High priority GPU queue"); `.granite.patch` still takes a
  transfer-only queue family if there is one, which gets no priority request, so the compute
  queue's is unaffected. Without such a queue, without host query reset or without timestamps on
  it, the copy stays where it was. The performance stats name it "readback copy (transfer queue)"
  when it moved, and "encode total" then ends with the compute passes. Checked on lavapipe
  (software Vulkan, one queue, the new path forced with `PYROWAVE_TEST_FORCE_TRANSFER_READBACK`):
  the coded blocks differ from the unpatched library no more than two runs of the unpatched one
  differ from each other, and not like a stale or partly copied frame would.

- `0004-rate-control-quality-threshold.patch`: `pyrowave_encoder_set_quality_threshold(encoder,
  bucket)` (ALVR extension, 0 = off = upstream behaviour). The rate control sorts every possible
  quantisation step into buckets by weighted distortion per saved byte and, upstream, applies them
  from the cheapest on only until the frame fits `maximum_bitstream_size`, so every frame comes out
  exactly at the limit. With a threshold, every step in a bucket below it is applied as well
  (`resolve_rate_control.comp`; the threshold rides in the upper 16 bits of the existing push
  constant, so the embedded layout is unchanged), and frames that are easy to code come out smaller;
  the limit stays the upper bound and the bitstream format is the same. Offline on 12 No Man's Sky
  frames at 2.0 bpp (C:\Temp\pyrowave_study): threshold 52 left the ground scenes at 2.0 bpp and
  cut the cockpit scenes to 1.19-1.31 bpp at 45.9-46.2 dB luma PSNR (from 49.4-49.8), the same
  PSNR a fixed limit of that size gives. slangmosh (Granite's shader packer) cannot be built from
  PyroWave's minimal Granite checkout, so the changed shader was compiled with the Vulkan SDK's
  glslc and spliced into `shaders/slangmosh.hpp` with `tools/splice_spirv.py` (later programs'
  offsets move); the unchanged shader spliced the same way gave the same sizes and PSNR as the
  original DLL (which itself is not bit-identical from run to run), and pyrowave-c-test passes.
  To change the shader again: edit it on top of 0001-0004 and rerun the tool on the *original*
  slangmosh.hpp.

- `0005-upstream-rate-control-fixes.patch`: two encoder-only fixes made upstream after the pinned
  commit, taken over alone (upstream has moved on to C API 1.0): e87453a9, the distortion of
  dropping a whole 8x8 block was not weighted like that of every other step
  (`wavelet_quant.comp`), and e79b2736, the prefix scan over the buckets stopped one step short
  (`analyze_rate_control_finalize.comp`). Offline on game recordings at the same size: +1.0 dB luma
  in cockpit and +0.3 dB in ground scenes at 2.0 bpp. `slangmosh.hpp` was made with
  `tools/splice_spirv.py` on top of 0004's, once per shader (the tool moves the offsets, so it can
  be run on its own output).
- `0006-viewing-model.patch`: `pyrowave_encoder_set_viewing_model(encoder, nyquist_cpd,
  chroma_weight, weight)` (ALVR extension, not called = upstream's weights). The rate control
  weights each wavelet band by how visible its error is, for a 96 dpi monitor at 1 m (65 pixels per
  degree); a headset's stream has far fewer (Vision Pro: 38.6 in the middle), so fine detail was
  given up too early. With 19.3 / 1.0 / 0.5946 (streamer setting "Weight detail for the headset"),
  0005 included, against 0004 at 2.0 bpp: luma +2.1 to +2.9 dB, chroma +0.3 to +1.5 dB; at quality
  target 52 the same size and luma +2.1 to +4.0 dB. SSIM and XPSNR agree. Only the mean of
  8x8 blocks in ground scenes is less exact (65.7 -> 63.2 dB, under 0.2 of an 8-bit step).

`*.granite.patch` apply to PyroWave's Granite checkout (made by `checkout_granite.sh`, not a
submodule), the others to PyroWave itself; `build_windows.ps1` does both.

To make a new one: apply the existing ones to a clean checkout of the pinned commit, change the
code, and save `git diff` as the next number.
