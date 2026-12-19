# Wolper Performance

Wolper Performance shows how well Paladins really runs, helps it run faster,
and keeps a record of every match. See the
[product guide](package/WolperPerformance/README.md).

It measures frame boundaries directly in the D3D11 or D3D9 `Present` hook,
including frames where no overlay is drawn. It provides current and match
average FPS, 1% and 0.1% lows, frametime, frame hitches, target stability, a
frametime graph, ping statistics, match time and objective state, process CPU
and memory, video-memory usage, adapter details, and display information.
Unfocused or invalid long frames are excluded from match statistics. Frame
history and derived values reset at each match boundary; the UI refresh
interval is configurable independently from per-frame collection.

Performance is a product of [Wolper](https://github.com/thprinkleth/Wolper),
at `runtime/products/performance` there. Its settings are kept in
`%APPDATA%\Wolper\performance.json`.

## License

The code is published to be read. [`LICENSE`](LICENSE) does not allow using,
changing or redistributing it without the author's permission.
