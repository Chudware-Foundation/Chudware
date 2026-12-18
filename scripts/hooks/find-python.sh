# Sourced by the hooks: sets PY to a Python that runs. Prefers the development venv
# (scripts/provision_venv.sh), else python3 or python on PATH. A candidate must actually
# start, because on Windows `python3` is often the Microsoft Store stub, which only prints
# "Python was not found" (and worktrees have no venv of their own).
PY=
for cand in .venv-mcp/bin/python .venv-mcp/Scripts/python.exe python3 python; do
    if "$cand" -c "" >/dev/null 2>&1; then PY=$cand; break; fi
done
if [ -z "$PY" ]; then
    echo "git hook: no working Python found (tried .venv-mcp, python3, python)." >&2
    exit 1
fi
