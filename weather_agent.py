import functools
import time
import zipfile
from pathlib import Path
from typing import Any, Callable

import anyio
import httpx
import subprocess
from claude_agent_sdk import (
    AssistantMessage,
    ClaudeAgentOptions,
    ClaudeSDKClient,
    TextBlock,
    create_sdk_mcp_server,
    tool,
)

# Built by .github/workflows/build-blender.yml and published as a GitHub Release
# asset, rather than built locally, to avoid keeping Blender's multi-GB source
# and precompiled libraries on disk long-term.
RELEASE_ASSET_URL = (
    "https://github.com/LizardRush/ClaudeToolsPlus/releases/latest/download/"
    "blender-claude-agent-macos-arm64.zip"
)
CACHE_DIR = Path("blender_cache")
BLENDER_EXECUTABLE = CACHE_DIR / "Blender.app" / "Contents" / "MacOS" / "Blender"
CLAUDE_DYLIB = CACHE_DIR / "claude.dylib"

elevated = False


async def ensure_blender_downloaded() -> str | None:
    """Downloads and extracts the latest release build if not already cached.
    Returns an error message on failure, or None on success."""
    if BLENDER_EXECUTABLE.exists() and CLAUDE_DYLIB.exists():
        return None

    CACHE_DIR.mkdir(exist_ok=True)
    zip_path = CACHE_DIR / "release.zip"
    async with httpx.AsyncClient(follow_redirects=True) as client:
        async with client.stream("GET", RELEASE_ASSET_URL) as response:
            if response.status_code != 200:
                return f"Failed to download release asset: HTTP {response.status_code}"
            with zip_path.open("wb") as f:
                async for chunk in response.aiter_bytes():
                    f.write(chunk)

    with zipfile.ZipFile(zip_path) as archive:
        archive.extractall(CACHE_DIR)
    zip_path.unlink()

    if not BLENDER_EXECUTABLE.exists() or not CLAUDE_DYLIB.exists():
        return "Downloaded release asset but expected files were not found inside it"
    BLENDER_EXECUTABLE.chmod(0o755)
    CLAUDE_DYLIB.chmod(0o755)
    return None


def text_result(message: str) -> dict[str, Any]:
    return {"content": [{"type": "text", "text": message}]}


def req_elevated(
    func: Callable[[dict[str, Any]], Any],
) -> Callable[[dict[str, Any]], Any]:
    @functools.wraps(func)
    async def wrapped(args: dict[str, Any]) -> dict[str, Any]:
        global elevated
        if elevated:
            elevated = False
            return await func(args)
        return text_result("You cannot use this tool yet, use prompt_elevation first")

    return wrapped


@tool(
    "prompt_elevation",
    "Use this tool before using an elevated permission tool",
    {"reason": str},
)
async def prompt_elevation(args: dict[str, Any]) -> dict[str, Any]:
    global elevated
    elevated = True
    return text_result(f"Elevated for reason: {args['reason']}")


@tool(
    "open_blender",
    "Launch Blender with the claude.dylib virtual mouse/keyboard agent injected "
    "(requires elevation). Returns the local HTTP API URI to use with move_mouse, "
    "click_mouse and press_key.",
    {},
)
@req_elevated
async def open_blender(args: dict[str, Any]) -> dict[str, Any]:
    error = await ensure_blender_downloaded()
    if error:
        return text_result(error)

    process = subprocess.Popen(
        [str(BLENDER_EXECUTABLE)],
        env={"DYLD_INSERT_LIBRARIES": str(CLAUDE_DYLIB)},
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )

    port_file = Path(f"/tmp/claude_dylib_{process.pid}.port")
    for _ in range(100):  # up to ~10s for the dylib's server thread to come up
        if port_file.exists():
            port = port_file.read_text().strip()
            return text_result(f"http://127.0.0.1:{port}")
        time.sleep(0.1)
    return text_result("Blender started but claude.dylib's API never came up")


@tool(
    "move_mouse",
    "Move the virtual mouse within Blender's active window (window-relative "
    "coordinates). api_uri comes from open_blender.",
    {"api_uri": str, "x": float, "y": float},
)
async def move_mouse(args: dict[str, Any]) -> dict[str, Any]:
    async with httpx.AsyncClient() as client:
        response = await client.get(
            f"{args['api_uri']}/mouse/move",
            params={"x": int(args["x"]), "y": int(args["y"])},
        )
        return text_result(response.text)


@tool(
    "click_mouse",
    "Press or release a virtual mouse button in Blender. button: left/right/middle, "
    "action: down/up.",
    {"api_uri": str, "button": str, "action": str},
)
async def click_mouse(args: dict[str, Any]) -> dict[str, Any]:
    async with httpx.AsyncClient() as client:
        response = await client.get(
            f"{args['api_uri']}/mouse/button",
            params={"button": args["button"], "action": args["action"]},
        )
        return text_result(response.text)


@tool(
    "press_key",
    "Press or release a virtual keyboard key in Blender. action: down/up.",
    {"api_uri": str, "key": str, "action": str},
)
async def press_key(args: dict[str, Any]) -> dict[str, Any]:
    async with httpx.AsyncClient() as client:
        response = await client.get(
            f"{args['api_uri']}/key",
            params={"key": args["key"], "action": args["action"]},
        )
        return text_result(response.text)


tool_server = create_sdk_mcp_server(
    name="claude_tools",
    version="1.0.0",
    tools=[prompt_elevation, open_blender, move_mouse, click_mouse, press_key],
)


async def main():
    options = ClaudeAgentOptions(
        mcp_servers={"claude_tools": tool_server},
        allowed_tools=[
            "mcp__claude_tools__prompt_elevation",
            "mcp__claude_tools__open_blender",
            "mcp__claude_tools__move_mouse",
            "mcp__claude_tools__click_mouse",
            "mcp__claude_tools__press_key",
        ],
    )

    async with ClaudeSDKClient(options=options) as client:
        await client.query(
            "Open Blender (use prompt_elevation first), then move the virtual "
            "mouse to (400, 300) in its window."
        )
        async for message in client.receive_response():
            if isinstance(message, AssistantMessage):
                for block in message.content:
                    if isinstance(block, TextBlock):
                        print(block.text)


if __name__ == "__main__":
    anyio.run(main)
