# slicer-mcp

An MCP server that lets Claude, Gemini or a local model work with both mod slicers
(Snapmaker Orca Mod and BambuStudio Mod) and your printers over the home network.

It can find presets, arrange and slice models, open them in the app, upload to a
printer, start, pause, resume and cancel prints, and take camera pictures.

## Set up (macOS)

Run this on the computer that has the slicers. It needs Python 3.10 or newer.

```bash
cd sNorca/tools/slicer-mcp
python3 -m venv ~/.slicer-mcp/venv
~/.slicer-mcp/venv/bin/pip install .
mkdir -p ~/.slicer-mcp && cp config.example.json ~/.slicer-mcp/config.json
chmod 600 ~/.slicer-mcp/config.json
open -e ~/.slicer-mcp/config.json      # printer addresses and codes
~/.slicer-mcp/venv/bin/slicer-mcp check
```

Run `pip install .` again after each `git pull`.

Put both apps in `/Applications`, or point to them:

```json
"slicers": { "snapmaker": { "executable": "/path/to/Snapmaker_Orca_Mod.app/Contents/MacOS/Snapmaker_Orca_Mod" } }
```

### Printer settings

| Printer | What to put in the config |
| --- | --- |
| Snapmaker U1 | `type: snapmaker_u1`, `host` (IP on the printer's Wi-Fi screen), `api_key` only if Moonraker asks for one |
| Other Klipper | `type: moonraker`, `host`, optionally `port`, `api_key`, `snapshot_url` |
| Bambu Lab | `type: bambu`, `host`, `serial`, `access_code`; turn on LAN Only and Developer Mode on the printer |

For Bambu cameras, `camera` is `auto` by default. A1 and P1 send JPEG pictures.
X1, H2 and P2 need `ffmpeg` (`brew install ffmpeg`).

Models read files only from the workspace (`~/.slicer-mcp/workspace`) and the
folders in `model_dirs`.

## Connect a model

Use the full path to `slicer-mcp`, for example `/Users/you/.slicer-mcp/venv/bin/slicer-mcp`.

**Claude Code**

```bash
claude mcp add slicer -- ~/.slicer-mcp/venv/bin/slicer-mcp
```

**Claude Desktop** (`~/Library/Application Support/Claude/claude_desktop_config.json`),
**Gemini CLI** (`~/.gemini/settings.json`) and
**Antigravity** (`~/.gemini/config/mcp_config.json`) all take:

```json
{ "mcpServers": { "slicer": { "command": "/Users/you/.slicer-mcp/venv/bin/slicer-mcp" } } }
```

**Local models.** `slicer-mcp chat` is a small agent loop for any OpenAI-compatible
server with tool calling (llama.cpp with `--jinja`, LM Studio, Ollama):

```bash
slicer-mcp chat --base-url http://PC-ADDRESS:8080/v1 --model local-agent --vision
```

Drop `--vision` for a text-only model. `SLICER_LLM_URL`, `SLICER_LLM_MODEL` and
`SLICER_LLM_KEY` work in place of the options.

Apps that want a URL can use `slicer-mcp serve --http` (this computer only,
`http://127.0.0.1:8765/mcp`).

## Using the apps' built-in connector

Both mod apps can also serve MCP themselves (see `docs/ai-connector.md`), using the
printer the app is connected to. To give a local model that instead of this server:

```bash
slicer-mcp chat --url http://127.0.0.1:13640/mcp/TOKEN --url http://127.0.0.1:13641/mcp/TOKEN
```

## Approving prints

Starting, resuming and cancelling a print ask you first, in a dialog on this
computer. Nothing happens if you do not answer within two minutes. Pausing needs
no approval, so a model that sees a failure on the camera can stop the damage.

- `"approval": "terminal"`: the request waits until you run `slicer-mcp approve CODE`.
- `"approval": "off"`: no questions. A model can then start a print on a bed that is not clear.

A model that can also run shell commands on this computer could change the config
or talk to the printer itself; the dialog only guards these tools.

## Limits

- The server looks at the camera when a model asks. It does not watch on its own.
- Snapmaker U1: the file's tool numbers decide the toolhead, so load filaments in
  the same order as the `filaments` list.
- Printer certificates on the LAN are self-signed and are not verified.

## Tested with

Stand-in printers on localhost (`pytest tests`), and slicing with the command line
of upstream OrcaSlicer 2.5.4 using Snapmaker U1 and Bambu A1 presets. Not yet run
against the two mod apps on macOS or against a real printer.
