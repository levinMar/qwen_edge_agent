## Development notes

### Python environment

This repo’s `pyproject.toml` declares `requires-python = ">=3.12"`. If you run the tests with a system Python (for example 3.10), you will likely hit missing dependencies (e.g. `ModuleNotFoundError: No module named 'fastapi'`).

Use the repo venv directly:

```powershell
.\.venv\Scripts\python.exe --version
.\.venv\Scripts\python.exe test_main.py
```

Or recreate your own venv (requires Python 3.12 installed):

```powershell
python -m venv .venv
.\.venv\Scripts\pip.exe install -r requirements.txt
.\.venv\Scripts\python.exe test_main.py
```

### WSL

Use the WSL virtual environment explicitly when running from Ubuntu. This avoids cases where an activated shell prompt still resolves `python3` to a different interpreter:

```bash
cd "/mnt/c/Users/Administrator/Desktop/2 - Dev & Projects/qwen_edge_agents"
python3 -m venv .venv-wsl
.venv-wsl/bin/python -m pip install -r requirements.txt
.venv-wsl/bin/python compare.py
```

To diagnose an import error, check the interpreter and package together:

```bash
which python3
python3 -m pip show dashscope
.venv-wsl/bin/python -m pip show dashscope
```

### Dependency sources

There are two dependency declarations:

* `pyproject.toml`: loose minimum versions (good for packaging / `uv sync`)
* `requirements.txt`: pinned versions (good for reproducible installs)

If you intend to publish/distribute this project, consider moving `requirements.txt` pins into a lockfile workflow (e.g. `uv.lock` / `poetry.lock`) and keeping `pyproject.toml` as the source of truth.

### Constrained taxonomy

`inference.constrained_diagnose()` expects the model to return enum *names* that match `diagnostics.proto`:

* Healthy / no visible issue: `issue_type="ISSUE_UNKNOWN"` and `severity="NONE"`
* Real but out-of-taxonomy anomaly: `issue_type="OTHER"`

The parser strips markdown code fences if the model wraps the JSON.

### DashScope request timeout and retries

`DASHSCOPE_REQUEST_TIMEOUT_SECONDS` sets the model HTTP request timeout in seconds and defaults to 60. The DashScope SDK handles local image uploads separately with its own timeout.

Inference makes up to three attempts for connection errors, timeouts, and retryable HTTP responses such as rate limiting or temporary service failures. It uses exponential backoff with jitter between attempts.

### ESP32 Nanopb protocol

The ESP32 firmware accepts these command formats on the command UART:

* `HEX:<protobuf-hex>\n` for simple serial bridges.
* Binary `A5 5A <uint16 little-endian length> <EdgeCommand protobuf> <uint16 little-endian CRC-16/CCITT-FALSE>` for framed transport.
* The previous JSON line format as a migration fallback.

Nanopb bindings and runtime sources are in `firmware/esp32_smart_rover_01/`. The generated bindings use `diagnostics.options` for static string limits. Regenerate them with:

```powershell
uv pip install --python .\.venv\Scripts\python.exe grpcio-tools
& .\.venv\Scripts\python.exe .\.venv\Lib\site-packages\nanopb\generator\nanopb_generator.py --output-dir firmware\esp32_smart_rover_01 diagnostics.proto
```

Build the ESP-IDF target with `idf.py set-target esp32s3` followed by `idf.py build`.

