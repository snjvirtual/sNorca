"""A small agent loop so a local model can use the same tools.

Works with any OpenAI-compatible server that supports tool calls (llama.cpp
with --jinja, LM Studio, Ollama, vLLM). Claude and Gemini CLI do not need
this: they speak MCP themselves.
"""
from __future__ import annotations

import argparse
import asyncio
import json
import os
import sys
from contextlib import AsyncExitStack
from urllib import error, request

from mcp import Client, StdioServerParameters

SYSTEM = """You operate the user's slicers and 3D printers with the tools provided.
Look things up with tools instead of guessing names or files. Do one step at a time.
Only start, resume or cancel a print when the user asked for it."""

MAX_STEPS = 25
MAX_RESULT = 12_000


def add_arguments(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--base-url", default=os.environ.get("SLICER_LLM_URL", "http://127.0.0.1:8080/v1"),
                        help="OpenAI-compatible endpoint (default %(default)s)")
    parser.add_argument("--model", default=os.environ.get("SLICER_LLM_MODEL", "local-agent"))
    parser.add_argument("--api-key", default=os.environ.get("SLICER_LLM_KEY"))
    parser.add_argument("--url", action="append", default=[],
                        help="use a running app's AI connector address instead of this server (repeat for both apps)")
    parser.add_argument("--vision", action="store_true", help="the model can look at camera pictures")
    parser.add_argument("prompt", nargs="*", help="one request; leave out for an interactive chat")


def complete(args, messages: list, tools: list) -> dict:
    body = json.dumps({"model": args.model, "messages": messages, "tools": tools, "temperature": 0.2}).encode()
    headers = {"Content-Type": "application/json"}
    if args.api_key:
        headers["Authorization"] = f"Bearer {args.api_key}"
    req = request.Request(args.base_url.rstrip("/") + "/chat/completions", data=body, headers=headers)
    try:
        with request.urlopen(req, timeout=900) as resp:
            return json.loads(resp.read())["choices"][0]["message"]
    except error.HTTPError as exc:
        raise RuntimeError(f"Model server answered {exc.code}: {exc.read().decode('utf-8', 'replace')[:500]}") from exc
    except (error.URLError, OSError) as exc:
        raise RuntimeError(f"Cannot reach the model server at {args.base_url}: {exc}") from exc


async def turn(args, owners: dict, messages: list, tools: list) -> str:
    """Let the model call tools until it answers in words."""
    for _ in range(MAX_STEPS):
        reply = await asyncio.to_thread(complete, args, messages, tools)
        calls = reply.get("tool_calls") or []
        messages.append({"role": "assistant", "content": reply.get("content") or "",
                         **({"tool_calls": calls} if calls else {})})
        if not calls:
            return reply.get("content") or ""
        pictures = []
        for call in calls:
            name = call["function"]["name"]
            try:
                raw = call["function"].get("arguments") or "{}"
                arguments = json.loads(raw) if isinstance(raw, str) else raw
                print(f"  > {name} {json.dumps(arguments)}", file=sys.stderr)
                client, tool_name = owners[name]
                result = await client.call_tool(tool_name, arguments)
                parts = []
                for block in result.content:
                    if block.type == "text":
                        parts.append(block.text)
                    elif block.type == "image":
                        pictures.append(f"data:{block.mime_type};base64,{block.data}")
                        parts.append("(picture attached)" if args.vision
                                     else "(picture saved in the workspace snapshots folder; you cannot see it)")
                text = "\n".join(parts)
                if result.is_error:
                    text = "ERROR: " + text
            except Exception as exc:  # the model gets the message and can correct itself
                text = f"ERROR: {exc}"
            messages.append({"role": "tool", "tool_call_id": call.get("id", name), "content": text[:MAX_RESULT]})
        if pictures and args.vision:
            messages.append({"role": "user", "content": [
                {"type": "text", "text": "Camera picture from the tool call above."},
                *[{"type": "image_url", "image_url": {"url": url}} for url in pictures],
            ]})
    return "Stopped after too many tool calls."


async def session(args) -> None:
    targets = args.url or [StdioServerParameters(command=sys.executable, args=["-m", "slicer_mcp", "serve"],
                                                 env=dict(os.environ))]
    async with AsyncExitStack() as stack:
        tools, owners = [], {}
        for number, target in enumerate(targets, 1):
            client = await stack.enter_async_context(Client(target))
            for t in (await client.list_tools()).tools:
                # Both apps have the same tool names, so number them when there are two.
                name = f"app{number}_{t.name}" if len(targets) > 1 else t.name
                owners[name] = (client, t.name)
                label = f"[app{number}] " if len(targets) > 1 else ""
                tools.append({"type": "function", "function": {
                    "name": name, "description": label + (t.description or ""), "parameters": t.input_schema}})
        messages = [{"role": "system", "content": SYSTEM}]
        if args.prompt:
            messages.append({"role": "user", "content": " ".join(args.prompt)})
            print(await turn(args, owners, messages, tools))
            return
        print(f"{args.model} with {len(tools)} tools. Type a request, or Ctrl-D to quit.")
        while True:
            try:
                text = (await asyncio.to_thread(input, "> ")).strip()
            except EOFError:
                return
            if text:
                messages.append({"role": "user", "content": text})
                try:
                    print(await turn(args, owners, messages, tools))
                except RuntimeError as exc:
                    print(exc)


def run(args) -> int:
    try:
        asyncio.run(session(args))
    except KeyboardInterrupt:
        pass
    except RuntimeError as exc:
        print(exc, file=sys.stderr)
        return 1
    return 0
