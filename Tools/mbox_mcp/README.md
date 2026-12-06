# MBox MCP server

Lets an AI agent drive the rack through the Model Context Protocol (stdio).

- `mbox_tcp_client.py`: `MBoxTCPClient`, an asyncio client for the rack's TCP protocol
  (`Sources/TCPServer/MBoxComAPI.h`). It says hello, pings every 0.5 s, matches responses by id,
  keeps the last 500 events, and reconnects lazily on the next request after a disconnect.
  Standard library only.
- `mbox_mcp_server.py`: the MCP server. Its tool registry (`build_registry`) has one tool per
  rack method, with the same name and params, plus `getRecentEvents` and `waitForEvent` for
  the events the rack pushes.

To validate a buffer size or the latency: `getPerformance` (callback timing, load, overruns,
xruns, the actual buffer size and the driver's latencies; also pushed as `performance` events
about once a second) and `measureLoopbackLatency` (patch an output to an input with a cable,
stop the transport, call it, then `waitForEvent` with `["loopbackResult"]`).

For the latency policy: `getLatency` (every live input's latency per bus, what makes it up, and
the warnings: plugin chains on a live path above the threshold; also pushed as `latency` events
when a figure changes), `setLiveLatencyWarning` (the threshold), `setLiveBypassesMaster` (a bus's
live inputs skip its latent master: none of its latency, none of its processing),
`setTrackAlignmentGroup` (live inputs kept phase-aligned with each other), and `getEffects`,
which also gives each plugin's and the chain's latency.

## Setup

```sh
python3 -m venv .venv && .venv/bin/pip install -r requirements.txt   # Python >= 3.10
.venv/bin/python mbox_mcp_server.py --host 127.0.0.1 --port 5050     # or MBOX_HOST / MBOX_PORT
```

If the rack was started with `ONE_BOX_DATA_TCP_SECRET`, set the same variable for the MCP
server: it then sends the secret in hello.

Register it with Claude Code:

```sh
claude mcp add mbox -- /path/to/Tools/mbox_mcp/.venv/bin/python /path/to/Tools/mbox_mcp/mbox_mcp_server.py
```

When a method is added to `MBoxComAPI.h`, add a `rack_tool(...)` line in `build_registry`.
