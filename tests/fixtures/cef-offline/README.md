# Offline CEF performance probe

Use this page when a CEF navigation feels slow. It separates work in the
renderer from network requests and reports machine-readable results in the
window title and in `#result`. It makes no resource requests and checks that
each run did the expected work.

Use the same [CEF 126.2.18 Windows x86 sample][sample] on both Windows and
Vitreo. Its archive SHA-256 is
`fab490f5a5800c08233e93165747990210e7eddf70a6132f61b9ffe011092532`.
Copy the sample's complete `Release` directory and `probe.html` into
`C:\cef` on each system. Use a dedicated Vitreo capsule, and give each run
a fresh profile. The browser version is pinned for offline testing only.

```powershell
C:\cef\cefclient.exe --url=file:///C:/cef/probe.html#script --cache-path=C:\cef-profiles\script-1
```

```sh
vitreo run 'C:\cef\cefclient.exe' --capsule cef-offline-probe -- \
  '--url=file:///C:/cef/probe.html#script' '--cache-path=C:\cef-profiles\script-1'
```

Run each mode separately with the window visible. Record the JSON after
`Offline probe` in the title. On Windows,
`./collect-windows.ps1 -CefClient C:\cef\cefclient.exe` does this
automatically from an interactive PowerShell session.

| Mode | Work | Result fields |
| --- | --- | --- |
| `#script` | 8,388,608 dependent typed-array iterations after warmup | `firstElapsedMs`, `elapsedMs`, checksum `691295864` |
| `#layout` | Build 768 grid cells and force 48 layouts | `buildMs`, `layoutMs`, checksum `26088` |
| `#paint` | Draw a checkerboard on 90 animation callbacks | `drawMs`, callback median and 95th percentile |

The completion frame has green, yellow, blue, and magenta tiles. Red
indicates an error. Use window capture to measure the first frame with all
four completion tiles. Callback timings and the result title measure
browser-side work; neither confirms when the compositor displayed pixels.

On Vitreo, the existing `tools/perf/paint_timeline/guest_windows.py
--capsule cef-offline-probe` helper can read the title. Run
`tools/perf/paint_timeline/paint_timeline.py --capsule cef-offline-probe`
before launch to capture only the test windows. Require the four colors
in two consecutive captures and record the first of the two timestamps.
If the title announces completion but those pixels never appear, inspect
the D3D back buffer and the host presentation target before interpreting
any callback timing as on-screen responsiveness.

For CPU attribution, use `probe.html?repeat=96#script` to give a sampler a
longer window. The fixture verifies every repetition and reports the median
in `elapsedMs`. Take timing comparisons in a separate run with tracing off.
Compare candidate and baseline on the same host, with fresh profiles and
the same startup and cache conditions. Windows numbers from different
hardware indicate which stage to investigate; they are not an acceptance
threshold.

[sample]: https://cef-builds.spotifycdn.com/cef_binary_126.2.18+g3647d39+chromium-126.0.6478.183_windows32_client.tar.bz2
