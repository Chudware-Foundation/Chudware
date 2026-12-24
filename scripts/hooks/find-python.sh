# Sourced by the hooks: sets PY to a Python that runs. Prefers the development venv
# (scripts/provision_venv.sh) of this checkout, then the main checkout's, because worktrees
# rarely have their own and a Python from PATH may lack the packages check.py needs. Last
# comes python3 or python on PATH. A candidate must actually start, because on Windows
# `python3` is often the Microsoft Store stub, which only prints "Python was not found".
PY=
MAIN=$(dirname "$(git rev-parse --git-common-dir)")
for cand in .venv-mcp/bin/python .venv-mcp/Scripts/python.exe \
            "$MAIN/.venv-mcp/bin/python" "$MAIN/.venv-mcp/Scripts/python.exe" python3 python; do
    if "$cand" -c "" >/dev/null 2>&1; then PY=$cand; break; fi
done
if [ -z "$PY" ]; then
    echo "git hook: no working Python found (tried .venv-mcp, python3, python)." >&2
    exit 1
fi
