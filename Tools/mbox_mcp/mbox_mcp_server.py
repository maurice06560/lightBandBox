#!/usr/bin/env python3
"""An MCP server (stdio) that lets an AI agent drive the MBox rack.

Each rack method of Sources/TCPServer/MBoxComAPI.h is one tool, under the same name and with the
same params; the tool's result is the rack's result as JSON. "hello" and "ping" are not tools:
MBoxTCPClient handles the session. Two more tools read the events the rack pushes
(getRecentEvents, waitForEvent), e.g. to follow a playlist load or read the tuner.

Usage: python3 mbox_mcp_server.py [--host HOST] [--port PORT]
       (or the MBOX_HOST / MBOX_PORT environment variables)
Logs go to stderr: stdout carries the MCP protocol.
"""

import argparse
import asyncio
import json
import logging
import os
import sys
from dataclasses import dataclass
from typing import Any, Awaitable, Callable

import mcp.types as types
from mcp.server.lowlevel import Server
from mcp.server.stdio import stdio_server

from mbox_tcp_client import DEFAULT_PORT, MBoxError, MBoxTCPClient

log = logging.getLogger("MBoxMCPServer")

Handler = Callable[[MBoxTCPClient, dict], Awaitable[Any]]


#===================================================================================================
# The tool registry
#===================================================================================================
@dataclass(frozen=True)
class ToolSpec:
    name: str
    description: str
    properties: dict
    required: tuple
    read_only: bool
    handler: Handler

    def to_mcp(self):
        schema = {"type": "object", "properties": self.properties, "additionalProperties": False}
        if self.required:
            schema["required"] = list(self.required)
        return types.Tool(
            name=self.name,
            description=self.description,
            input_schema=schema,
            annotations=types.ToolAnnotations(read_only_hint=self.read_only,
                                              destructive_hint=False,
                                              open_world_hint=False))


class ToolRegistry:
    def __init__(self):
        self._tools = {}

    def add(self, spec):
        assert spec.name not in self._tools, spec.name
        self._tools[spec.name] = spec

    def get(self, name):
        return self._tools.get(name)

    def list(self):
        return [spec.to_mcp() for spec in self._tools.values()]

    def names(self):
        return list(self._tools)


#===================================================================================================
# Schemas shared by the tools
#===================================================================================================
def integer(description, minimum=None):
    schema = {"type": "integer", "description": description}
    if minimum is not None:
        schema["minimum"] = minimum
    return schema


def number(description, minimum=None, maximum=None):
    schema = {"type": "number", "description": description}
    if minimum is not None:
        schema["minimum"] = minimum
    if maximum is not None:
        schema["maximum"] = maximum
    return schema


def string(description, enum=None):
    schema = {"type": "string", "description": description}
    if enum:
        schema["enum"] = list(enum)
    return schema


def boolean(description):
    return {"type": "boolean", "description": description}


PLAYLIST = string("Playlist name, as returned by getPlaylists")
SONG = string("Song name, as returned by getSongs")
BUS = integer("Mix bus number, 1-based", 1)
TRACK = integer("The track's trackId, as returned by getMix", 1)
VOLUME_DB = number("Volume in dB (0 = unity, negative to attenuate)")
BALANCE = number("Balance from -1 (left) to +1 (right), 0 = centre", -1, 1)
POSITION = string("Position as \"bar.beat.division.tick\" (e.g. \"17.1.1.0\"; 960 ticks per quarter note)")
EFFECT = {"type": ["integer", "string"],
          "description": "The effect: its 0-based index in the chain, or its instanceId (a string, stable when "
                         "effects move), as listed by getEffects"}

TARGET = {
    "description": "Which effect chain: a bank slot, a track's insert chain, or a bus's master chain. "
                   "Give exactly one of the three keys.",
    "oneOf": [
        {"type": "object", "additionalProperties": False, "required": ["slot"],
         "properties": {"slot": {"type": "object", "additionalProperties": False, "required": ["bank", "slot"],
                                 "properties": {"bank": integer("Bank number, 1-based", 1),
                                                "slot": integer("Slot number in the bank, 1-based", 1)}}}},
        {"type": "object", "additionalProperties": False, "required": ["insert"],
         "properties": {"insert": {"type": "object", "additionalProperties": False, "required": ["bus", "track"],
                                   "properties": {"bus": BUS, "track": TRACK}}}},
        {"type": "object", "additionalProperties": False, "required": ["master"],
         "properties": {"master": {"type": "object", "additionalProperties": False, "required": ["bus"],
                                   "properties": {"bus": BUS}}}},
    ],
}

EVENT_NAMES = ("transport", "playlistLoading", "playlistLoaded", "songChanged", "mixChanged",
               "deviceChanged", "deviceLost", "tunerChanged", "tuner", "performance", "loopbackResult", "latency",
               "error")


#===================================================================================================
# Handlers
#===================================================================================================
def forward(method):
    """A handler sending the tool's arguments as the params of one rack request."""

    async def handler(client, arguments):
        return await client.request(method, arguments or None)

    return handler


async def get_recent_events(client, arguments):
    since = arguments.get("sinceSeq", 0)
    names = arguments.get("events") or None
    limit = arguments.get("limit", 50)

    events = client.events_since(since, names)
    # Transport events arrive up to 20 times a second: unless asked for, only the last one is kept
    if not names:
        last_transport = next((e for e in reversed(events) if e["event"] == "transport"), None)
        events = [e for e in events if e["event"] != "transport" or e is last_transport]

    return {"lastSeq": client.last_event_seq, "events": events[-limit:]}


async def wait_for_event(client, arguments):
    await client.connect()  # events only arrive while connected
    names = arguments["events"]
    timeout = arguments.get("timeoutSeconds", 10.0)
    event = await client.wait_for_event(names, timeout)
    return {"timedOut": event is None, "event": event}


#===================================================================================================
def rack_tool(name, description, properties=None, required=(), read_only=False):
    return ToolSpec(name, description, properties or {}, tuple(required), read_only, forward(name))


def build_registry():
    r = ToolRegistry()

    # Session state and playlists
    r.add(rack_tool("getState",
                    "The transport state: state, playlist, song, position, bpm, numerator, denominator, "
                    "loading, loadingProgress.", read_only=True))
    r.add(rack_tool("getPlaylists", "The names of all playlists. Result: {playlists: [string]}.", read_only=True))
    r.add(rack_tool("getPlaylistNames", "Same as getPlaylists (kept for parity with the C++ API).", read_only=True))
    r.add(rack_tool("getSongs", "The song names of a playlist, in order. Result: {songs: [string]}.",
                    {"playlist": PLAYLIST}, ["playlist"], read_only=True))
    r.add(rack_tool("renamePlaylist", "Renames a playlist. Rejected if newName is invalid or already used.",
                    {"playlist": PLAYLIST, "newName": string("The new playlist name")}, ["playlist", "newName"]))
    r.add(rack_tool("renameSong", "Renames a song of a playlist. Rejected if newName is invalid or already used.",
                    {"playlist": PLAYLIST, "song": SONG, "newName": string("The new song name")},
                    ["playlist", "song", "newName"]))
    r.add(rack_tool("selectSong",
                    "Selects a song. If its playlist isn't loaded yet, loading continues in the background "
                    "(playlistLoading events, then playlistLoaded): use waitForEvent with "
                    "[\"playlistLoaded\"] before playing.",
                    {"playlist": PLAYLIST, "song": SONG}, ["playlist", "song"]))

    # Transport
    r.add(rack_tool("play", "Starts playing the selected song."))
    r.add(rack_tool("pause", "Pauses playback, keeping the position."))
    r.add(rack_tool("stop", "Stops playback."))
    r.add(rack_tool("playFrom",
                    "Plays the selected song from a position (with the count-in when it is the left locator). "
                    "While playing, fades out first, then jumps there.",
                    {"position": POSITION}, ["position"]))

    # Mix
    r.add(rack_tool("getMix",
                    "The selected song's mix for one bus. Result: {tracks: [{trackId, name, type, volume (dB), "
                    "balance, mute, solo}]}.", {"bus": BUS}, ["bus"], read_only=True))
    r.add(rack_tool("setTrackVolume", "Sets a track's volume in one bus, for the selected song.",
                    {"bus": BUS, "track": TRACK, "volume": VOLUME_DB}, ["bus", "track", "volume"]))
    r.add(rack_tool("setTrackBalance", "Sets a track's balance in one bus, for the selected song.",
                    {"bus": BUS, "track": TRACK, "balance": BALANCE}, ["bus", "track", "balance"]))
    r.add(rack_tool("setTrackMute", "Mutes or unmutes a track in one bus, for the selected song.",
                    {"bus": BUS, "track": TRACK, "mute": boolean("true to mute")}, ["bus", "track", "mute"]))
    r.add(rack_tool("setTrackSolo", "Solos or unsolos a track in one bus, for the selected song.",
                    {"bus": BUS, "track": TRACK, "solo": boolean("true to solo")}, ["bus", "track", "solo"]))
    r.add(rack_tool("setTrackMonitor", "Switches input monitoring of a physical track (every bus), for the selected song: "
                    "when on, its input is also heard while the transport is stopped or paused.",
                    {"track": TRACK, "on": boolean("true to monitor")}, ["track", "on"]))
    r.add(rack_tool("setTrackAlignmentGroup",
                    "Sets the alignment group of a physical track's player (every song): live inputs in one group stay "
                    "sample-aligned with each other on every bus (two microphones on one source, a DI and a microphone); "
                    "each member is delayed to the group's slowest bank slot + inserts. Rebuilds the loaded playlist.",
                    {"track": TRACK, "group": integer("Group number, 1 to 16; 0 for none", 0)}, ["track", "group"]))
    r.add(rack_tool("setBusVolume", "Sets a bus's master volume.",
                    {"bus": BUS, "volume": VOLUME_DB}, ["bus", "volume"]))
    r.add(rack_tool("setBusBalance", "Sets a bus's master balance.",
                    {"bus": BUS, "balance": BALANCE}, ["bus", "balance"]))

    # Metronome
    r.add(rack_tool("setMetronomeVolume", "Sets the metronome (click) volume in one bus.",
                    {"bus": BUS, "volume": VOLUME_DB}, ["bus", "volume"]))
    r.add(rack_tool("setMetronomeState", "Sets the metronome mode for the selected song.",
                    {"state": string("off, a four-beat countdown only, or always on",
                                     ["off", "fourCountdownOnly", "on"])}, ["state"]))
    r.add(rack_tool("setMetronomeInMix", "Whether the click plays in a bus's mix at all (rack-wide setting).",
                    {"bus": BUS, "on": boolean("true to include the click in that bus")}, ["bus", "on"]))
    r.add(rack_tool("setLiveBypassesMaster",
                    "Whether a bus's live inputs bypass its master chain (rack-wide, off by default; for in-ear mixes "
                    "with a latent master). On: the master processes the WAVs and clicks only, and the live inputs join "
                    "after it, with none of its latency and none of its processing (they keep the master volume and "
                    "balance). Applied live with a short crossfade.",
                    {"bus": BUS, "on": boolean("true to route the live inputs around the master chain")}, ["bus", "on"]))

    # Effects
    r.add(rack_tool("getEffects",
                    "The plugins of an effect chain, in processing order. Result: {effects: [{instanceId, name, "
                    "manufacturer, format, category, position, bypassed, latency (samples the running plugin reports, "
                    "0 when not running)}], running, chainLatency (the chain's total in samples, null when not running), "
                    "chainPadding, latencyWarning (a live latency offender)}.",
                    {"target": TARGET}, ["target"], read_only=True))
    r.add(rack_tool("getEffectParameters",
                    "The parameters of one plugin (needs the playlist loaded). Result: {parameters: [{id, name, "
                    "value (0..1), text, label, default, numSteps, discrete, boolean, automatable, valueStrings, "
                    "physicalValue (null unless the plugin shows a number in a known unit), physicalUnit}]}.",
                    {"target": TARGET, "effect": EFFECT}, ["target", "effect"], read_only=True))
    r.add(rack_tool("setEffectParameter",
                    "Sets one plugin parameter, normalised 0..1 (needs the playlist loaded). Saved.",
                    {"target": TARGET, "effect": EFFECT,
                     "parameterId": string("The parameter's id, as returned by getEffectParameters"),
                     "value": number("Normalised value", 0, 1)},
                    ["target", "effect", "parameterId", "value"]))
    r.add(rack_tool("setEffectParameters",
                    "Sets several parameters of one plugin at once, normalised 0..1, saved once (needs the playlist "
                    "loaded). All or nothing.",
                    {"target": TARGET, "effect": EFFECT,
                     "values": {"type": "array", "minItems": 1,
                                "items": {"type": "object", "additionalProperties": False,
                                          "required": ["parameterId", "value"],
                                          "properties": {"parameterId": string("The parameter's id, as returned by "
                                                                               "getEffectParameters"),
                                                         "value": number("Normalised value", 0, 1)}}}},
                    ["target", "effect", "values"]))
    r.add(rack_tool("setEffectBypass", "Bypasses or re-enables one plugin of a chain.",
                    {"target": TARGET, "effect": EFFECT, "bypassed": boolean("true to bypass")},
                    ["target", "effect", "bypassed"]))
    r.add(rack_tool("getAvailableEffects",
                    "The installed plugins (the scanned list) that addEffect can add. Result: {effects: [{name, "
                    "manufacturer, format, category, identifier, uniqueId, numInputs, numOutputs}]}.",
                    read_only=True))
    r.add(rack_tool("addEffect",
                    "Adds a plugin to a chain. Rejected while playing or during an analysis capture. "
                    "Result: {instanceId}.",
                    {"target": TARGET,
                     "plugin": {"type": "object", "additionalProperties": False,
                                "required": ["name", "manufacturer", "format"],
                                "description": "The plugin, as listed by getAvailableEffects",
                                "properties": {"name": string("Plugin name"),
                                               "manufacturer": string("Plugin manufacturer"),
                                               "format": string("Plugin format, e.g. \"VST3\" or \"AudioUnit\""),
                                               "uniqueId": integer("The plugin's uniqueId, to tell apart plugins "
                                                                   "with the same name (0 or omitted: ignored)")}},
                     "position": integer("0-based position in the chain (default -1: last)", -1)},
                    ["target", "plugin"]))
    r.add(rack_tool("removeEffect",
                    "Removes a plugin from a chain. Rejected while playing or during an analysis capture.",
                    {"target": TARGET, "effect": EFFECT}, ["target", "effect"]))
    r.add(rack_tool("moveEffect",
                    "Moves a plugin to another position in its chain. Rejected while playing or during an "
                    "analysis capture.",
                    {"target": TARGET, "effect": EFFECT, "position": integer("The new 0-based position", 0)},
                    ["target", "effect", "position"]))
    r.add(rack_tool("getEffectPresets",
                    "The plugin's own programs (many VST3s have none: the list is then empty). "
                    "Result: {presets: [{index, name}]}.",
                    {"target": TARGET, "effect": EFFECT}, ["target", "effect"], read_only=True))
    r.add(rack_tool("loadEffectPreset", "Loads one of the plugin's programs, as listed by getEffectPresets.",
                    {"target": TARGET, "effect": EFFECT, "preset": integer("The preset's index", 0)},
                    ["target", "effect", "preset"]))

    # Tuner
    r.add(rack_tool("setTunerOn",
                    "Switches the tuner on, on its last input (1 at first). While on, that input is silent "
                    "everywhere else; read pitches with getRecentEvents/waitForEvent on [\"tuner\"]. "
                    "Result: {on, input}."))
    r.add(rack_tool("setTunerOff", "Switches the tuner off. Result: {on, input}."))
    r.add(rack_tool("selectTunerInput", "Changes the tuner's input. Rejected while the tuner is off.",
                    {"input": integer("Physical input of the audio device, 1-based", 1)}, ["input"]))

    # Performance and latency measurement
    r.add(rack_tool("getPerformance",
                    "How the audio callback keeps up, and the device's real settings. Result: {device (false: no "
                    "audio device, the null device runs), sampleRate, bufferSize, requestedBufferSize, inputLatency, "
                    "outputLatency (driver-reported, samples), inputLatencyMs, outputLatencyMs, windowValid, "
                    "callbackMeanUs, callbackMaxUs, load, peakLoad (over the last ~1 s; load 1.0 = a whole buffer "
                    "period), allTimeMaxUs, overruns, blocks, driverXruns (null when the driver reports none), "
                    "juceXruns, cpuUsage, droppedMidi (MIDI messages dropped: the queue to the MIDI sender was full), "
                    "stemUnderruns, liveThreads (threads processing the live inputs, audio thread included; 1: "
                    "serial), liveWorkgroupThreads, liveParallel, liveParallelShare, liveWorkerShare (share of live "
                    "jobs taken by the pool's other threads)}. "
                    "The rack also pushes this as \"performance\" events about once a second.",
                    read_only=True))
    r.add(rack_tool("resetPerformance",
                    "Restarts the figures counted since the device opened (allTimeMaxUs, overruns, blocks, xruns). "
                    "Result: the getPerformance data after the reset."))
    r.add(rack_tool("measureLoopbackLatency",
                    "Measures the real round-trip latency from a device output to a device input that a cable "
                    "patches together: plays a burst (-12 dBFS) four times over one second on the output. Needs a real "
                    "device and a stopped transport. The outcome arrives as a \"loopbackResult\" event (use "
                    "waitForEvent): {ok, message, output, input, sampleRate, bufferSize, measuredSamples, measuredMs, "
                    "reportedSamples, reportedMs, differenceSamples, differenceMs, peakToNoiseDb, repetitionsAgreeing, "
                    "repetitions}.",
                    {"output": integer("Device output channel, 1-based", 1),
                     "input": integer("Device input channel, 1-based", 1)}, ["output", "input"]))
    r.add(rack_tool("getLatency",
                    "The input-to-output latency. Result: {sampleRate, deviceInput, deviceOutput (driver-reported, "
                    "samples), playlistLoaded, masterChains [per bus], liveBypassesMaster [per bus], recordedReadAhead, "
                    "masterAlignment (recorded material is read ahead by these: no live cost), totalSamples, totalMs "
                    "[per bus: the worst live input], liveInputs: [{playerId, trackId, name, input, slotChain, inserts "
                    "[per bus], alignmentGroup, alignmentPadding [per bus], totalSamples [per bus], totalMs [per bus]}], "
                    "warningThreshold, warnings: [{kind: slotChain|insert|master, playerId/bank/slot, playerId/song/"
                    "trackId/bus or bus, name, latency}]}. The rack pushes the same as \"latency\" events when a figure "
                    "changes.",
                    read_only=True))
    r.add(rack_tool("setLiveLatencyWarning",
                    "The live latency warning threshold (rack-wide, default 32): a plugin chain on a live input's path "
                    "with more latency is listed in getLatency's warnings.",
                    {"samples": integer("Samples, 0 to disable, at most 4096", 0)}, ["samples"]))

    # Events (served from the client's history, not rack methods)
    r.add(ToolSpec(
        "getRecentEvents",
        "Events the rack pushed since sinceSeq (oldest first), each {seq, time, event, data}. Pass the "
        "returned lastSeq as sinceSeq next time to get only newer ones. Without an events filter, only the "
        "latest transport event is included. Event names: " + ", ".join(EVENT_NAMES) + ".",
        {"sinceSeq": integer("Only events with a greater seq (default 0: all kept events)", 0),
         "events": {"type": "array", "items": string("Event name", EVENT_NAMES),
                    "description": "Only these events (default: all)"},
         "limit": {"type": "integer", "minimum": 1, "maximum": 500, "description": "At most this many, the newest (default 50)"}},
        (), True, get_recent_events))
    r.add(ToolSpec(
        "waitForEvent",
        "Waits for the next event with one of the given names, e.g. [\"playlistLoaded\"] after selectSong. "
        "Result: {timedOut, event}.",
        {"events": {"type": "array", "items": string("Event name", EVENT_NAMES), "minItems": 1},
         "timeoutSeconds": number("How long to wait (default 10, at most 120)", 0, 120)},
        ("events",), True, wait_for_event))

    return r


#===================================================================================================
# The MCP server
#===================================================================================================
def text_result(payload, is_error=False):
    text = payload if isinstance(payload, str) else json.dumps(payload, ensure_ascii=False)
    return types.CallToolResult(content=[types.TextContent(type="text", text=text)], is_error=is_error)


def build_server(client, registry):
    async def on_list_tools(ctx, params):
        return types.ListToolsResult(tools=registry.list())

    async def on_call_tool(ctx, params):
        spec = registry.get(params.name)
        if spec is None:
            return text_result(f"Unknown tool {params.name}", is_error=True)

        arguments = dict(params.arguments or {})
        missing = [name for name in spec.required if name not in arguments]
        if missing:
            return text_result(f"{spec.name} needs {', '.join(missing)}", is_error=True)

        try:
            return text_result(await spec.handler(client, arguments))
        except MBoxError as e:
            return text_result(f"{spec.name} failed: {e}", is_error=True)

    return Server(
        "mbox",
        version="1.0.0",
        instructions="Controls the MBox audio rack (playlists, songs, transport, per-bus mixes, metronome, "
                     "plugin effects, tuner). Bus, bank, slot, track and input numbers are 1-based; effect "
                     "indexes are 0-based. Typical flow: getPlaylists -> getSongs -> selectSong -> "
                     "waitForEvent([\"playlistLoaded\"]) -> play. Mix tools act on the selected song.",
        on_list_tools=on_list_tools,
        on_call_tool=on_call_tool,
    )


async def main_async(host, port):
    # The rack's shared secret, when it has one (MBoxComAPI.h, "Access")
    client = MBoxTCPClient(host, port, client_name="mbox-mcp",
                           secret=os.environ.get("ONE_BOX_DATA_TCP_SECRET") or None)
    server = build_server(client, build_registry())

    try:
        await client.connect()
    except MBoxError as e:
        log.warning("MBoxMCPServer: %s (will retry on the first tool call)", e)

    try:
        async with stdio_server() as (read_stream, write_stream):
            await server.run(read_stream, write_stream, server.create_initialization_options())
    finally:
        await client.close()


def main():
    parser = argparse.ArgumentParser(description="MCP server for the MBox rack")
    parser.add_argument("--host", default=os.environ.get("MBOX_HOST", "127.0.0.1"))
    parser.add_argument("--port", type=int, default=int(os.environ.get("MBOX_PORT", DEFAULT_PORT)))
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()

    logging.basicConfig(stream=sys.stderr, level=logging.DEBUG if args.verbose else logging.INFO,
                        format="%(asctime)s %(levelname)s %(message)s")
    asyncio.run(main_async(args.host, args.port))


if __name__ == "__main__":
    main()
