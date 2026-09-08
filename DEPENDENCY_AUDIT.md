## Dependency audit (quick)

### What’s present

* `pyproject.toml` (PEP 621) declares runtime deps: `fastapi`, `uvicorn`, `pydantic`, `python-multipart`, `dashscope`, `protobuf`, `python-dotenv`, `requests`.
* `requirements.txt` pins a larger set including transitive deps and test-time deps (`httpx`, etc.).
* A checked-in venv exists at `.venv/` (contains Python 3.12 and installed packages).

### Notable issues / mismatches

* **Python version mismatch risk**: `pyproject.toml` requires Python `>=3.12`, so running with system Python 3.10/3.11 can fail unless you install deps appropriately.
* **Runtime vs test deps mixed**: tests rely on FastAPI’s TestClient stack (which pulls in `httpx`), but `pyproject.toml` has no explicit `optional-dependencies` group for tests.
* **Warning during tests**: `StarletteDeprecationWarning` appears when importing `fastapi.testclient.TestClient`. It doesn’t fail tests, but it may be worth pinning a compatible Starlette/FastAPI combo or filtering warnings in tests if you want clean output.

### Suggested next steps (optional)

* Add `[project.optional-dependencies]` groups in `pyproject.toml`:
  * `test = ["httpx>=0.28.0"]` (and optionally `pytest` if you switch runners)
* Decide whether `.venv/` should be committed; if not, add it to `.gitignore` and document setup in `DEVELOPMENT.md`.

