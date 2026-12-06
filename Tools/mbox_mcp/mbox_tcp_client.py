"""An asyncio client for the MBox rack's TCP server.

The protocol is described in Sources/TCPServer/MBoxComAPI.h: newline-delimited JSON, a "hello"
first, then requests answered by id, events pushed by the rack to every client, and a "ping" at
least every second (the rack drops clients silent for 5 s).

MBoxTCPClient connects lazily (the first request opens the connection) and reconnects the same
way after the rack went away, so a long-running process (the MCP server) survives rack restarts.
Standard library only.
"""

import asyncio
import collections
import itertools
import json
import logging
import time

PROTOCOL_VERSION = 1
DEFAULT_PORT = 5050
MAX_MESSAGE_BYTES = 65536
PING_INTERVAL_S = 0.5
RESPONSE_TIMEOUT_S = 10.0
CONNECT_TIMEOUT_S = 5.0
EVENT_HISTORY = 500

# ErrorCode in MBoxComAPI.h
ERROR_NAMES = {
    1: "parseError",
    2: "unknownMethod",
    3: "badParameters",
    4: "rejected",
    5: "helloRequired",
    6: "unsupportedVersion",
    7: "internalError",
    8: "responseTooLarge",
    9: "unauthorized",
}

log = logging.getLogger("MBoxTCPClient")


#===================================================================================================
class MBoxError(Exception):
    """A failed request. code is the rack's ErrorCode, or None for a connection problem."""

    def __init__(self, message, code=None):
        self.code = code
        self.code_name = ERROR_NAMES.get(code)
        label = f" ({self.code_name})" if self.code_name else ""
        super().__init__(f"{message}{label}")


#===================================================================================================
class MBoxTCPClient:
    """One connection to the rack.

    - request(method, params) sends a request and returns its result dict, or raises MBoxError.
    - Events are numbered (seq) and kept in a bounded history (events_since); the latest
      transport event's data is in `transport` (it arrives up to 20 times a second).
    - add_event_listener(callback) calls callback(name, data) for every event, on the event loop.

    All methods must be called from the same asyncio event loop.
    """

    def __init__(self, host="127.0.0.1", port=DEFAULT_PORT, client_name="mbox-python", secret=None):
        self.host = host
        self.port = port
        self.client_name = client_name
        self.secret = secret           # sent in hello when set (the rack's ONE_BOX_DATA_TCP_SECRET)
        self.server_info = {}          # hello's result
        self.transport = {}            # the latest transport event's data
        self.tuner = {}                # the latest tunerChanged event's data

        self._reader = None
        self._writer = None
        self._tasks = []
        self._pending = {}             # request id -> future of its response
        self._ids = itertools.count(1)
        self._connect_lock = asyncio.Lock()
        self._write_lock = asyncio.Lock()
        self._connected = False
        self._events = collections.deque(maxlen=EVENT_HISTORY)
        self._event_seq = 0
        self._listeners = []

    #===============================================================================================
    @property
    def connected(self):
        return self._connected

    #===============================================================================================
    async def connect(self):
        """Opens the connection and says hello, unless already connected. Raises MBoxError."""
        async with self._connect_lock:
            if self._connected:
                return

            try:
                self._reader, self._writer = await asyncio.wait_for(
                    asyncio.open_connection(self.host, self.port, limit=MAX_MESSAGE_BYTES * 2),
                    CONNECT_TIMEOUT_S)
            except (OSError, asyncio.TimeoutError) as e:
                raise MBoxError(f"Can't connect to the rack at {self.host}:{self.port}: {e}") from e

            self._connected = True
            self._tasks = [asyncio.create_task(self._read_loop())]

            hello = {"protocolVersion": PROTOCOL_VERSION, "client": self.client_name}

            if self.secret:
                hello["secret"] = self.secret

            try:
                self.server_info = await self._request_now("hello", hello)
            except MBoxError:
                await self._disconnect("hello failed")
                raise

            self._tasks.append(asyncio.create_task(self._ping_loop()))
            log.info("MBoxTCPClient: connected to %s:%d (%s)", self.host, self.port,
                     self.server_info.get("server", "?"))

    #===============================================================================================
    async def close(self):
        await self._disconnect("closed")

    #===============================================================================================
    async def request(self, method, params=None, timeout=RESPONSE_TIMEOUT_S):
        """Sends a request (connecting first if needed) and returns its result (a dict).
        Raises MBoxError on an error response, a timeout or a lost connection."""
        await self.connect()
        return await self._request_now(method, params, timeout)

    #===============================================================================================
    def events_since(self, seq=0, names=None):
        """The kept events with a sequence number above seq, oldest first, as
        {"seq", "time", "event", "data"} dicts, optionally only those named in names."""
        return [e for e in self._events
                if e["seq"] > seq and (not names or e["event"] in names)]

    @property
    def last_event_seq(self):
        return self._event_seq

    def add_event_listener(self, callback):
        self._listeners.append(callback)

    #===============================================================================================
    async def wait_for_event(self, names, timeout, predicate=None):
        """Waits for the next event named in names (and matching predicate(data), if given).
        Returns {"seq", "time", "event", "data"}, or None on timeout."""
        future = asyncio.get_running_loop().create_future()

        def listener(name, data):
            if name in names and (predicate is None or predicate(data)) and not future.done():
                future.set_result(self._events[-1])

        self._listeners.append(listener)
        try:
            return await asyncio.wait_for(future, timeout)
        except asyncio.TimeoutError:
            return None
        finally:
            self._listeners.remove(listener)

    #===============================================================================================
    async def _request_now(self, method, params=None, timeout=RESPONSE_TIMEOUT_S):
        if not self._connected:
            raise MBoxError("Not connected to the rack")

        request_id = next(self._ids)
        future = asyncio.get_running_loop().create_future()
        self._pending[request_id] = future

        message = {"id": request_id, "method": method}
        if params is not None:
            message["params"] = params

        try:
            await self._send(message)
            response = await asyncio.wait_for(future, timeout)
        except asyncio.TimeoutError:
            raise MBoxError(f"No answer to {method} within {timeout:g} s") from None
        finally:
            self._pending.pop(request_id, None)

        if "error" in response:
            error = response["error"] or {}
            raise MBoxError(error.get("message", "error"), error.get("code"))

        return response.get("result") or {}

    #===============================================================================================
    async def _send(self, message):
        data = (json.dumps(message, separators=(",", ":")) + "\n").encode("utf-8")
        if len(data) > MAX_MESSAGE_BYTES:
            raise MBoxError(f"Message too long ({len(data)} bytes)")

        async with self._write_lock:
            try:
                self._writer.write(data)
                await self._writer.drain()
            except (OSError, AttributeError) as e:
                await self._disconnect(f"send failed: {e}")
                raise MBoxError(f"Connection to the rack lost: {e}") from e

    #===============================================================================================
    async def _ping_loop(self):
        # Pings are fire-and-forget requests with id 0; their empty answers match no pending id
        while self._connected:
            await asyncio.sleep(PING_INTERVAL_S)
            try:
                await self._send({"id": 0, "method": "ping"})
            except MBoxError:
                return

    #===============================================================================================
    async def _read_loop(self):
        reason = "the rack closed the connection"
        try:
            while True:
                line = await self._reader.readline()
                if not line:
                    break
                if not line.strip():
                    continue
                try:
                    message = json.loads(line.decode("utf-8"))
                except ValueError:
                    log.warning("MBoxTCPClient: ignoring a line that is not JSON: %r", line[:200])
                    continue
                self._handle(message)
        except asyncio.CancelledError:
            return
        except (OSError, ValueError) as e:  # ValueError: a line over the reader's limit
            reason = f"read failed: {e}"

        await self._disconnect(reason)

    #===============================================================================================
    def _handle(self, message):
        if "event" in message:
            self._handle_event(message["event"], message.get("data") or {})
            return

        future = self._pending.get(message.get("id"))
        if future is not None and not future.done():
            future.set_result(message)

    #===============================================================================================
    def _handle_event(self, name, data):
        if name == "transport":
            self.transport = data
        elif name == "tunerChanged":
            self.tuner = data

        self._event_seq += 1
        self._events.append({"seq": self._event_seq, "time": time.time(), "event": name, "data": data})

        for listener in list(self._listeners):
            try:
                listener(name, data)
            except Exception:
                log.exception("MBoxTCPClient: event listener failed")

    #===============================================================================================
    async def _disconnect(self, reason):
        if not self._connected:
            return

        self._connected = False
        log.info("MBoxTCPClient: disconnected (%s)", reason)

        # Requests still waiting fail now rather than at their timeout
        for future in self._pending.values():
            if not future.done():
                future.set_exception(MBoxError(f"Disconnected from the rack: {reason}"))
        self._pending.clear()

        current = asyncio.current_task()
        for task in self._tasks:
            if task is not current:
                task.cancel()
        self._tasks = []

        if self._writer is not None:
            self._writer.close()
            try:
                await self._writer.wait_closed()
            except OSError:
                pass
        self._reader = self._writer = None
