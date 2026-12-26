"""shard.py INDEX COUNT: run one share of services/mcp as the gate does, with live output and stacks of what hangs."""
import glob, os, subprocess, sys, threading, time
i, n = map(int, sys.argv[1:])
files = sorted(f.replace('\\', '/') for f in glob.glob('services/mcp/test_*.py'))
files = sorted(files, key=lambda f: -os.path.getsize(f))[i::n]
print(len(files), 'files:', *files, sep='\n  ', flush=True)
def dump():
    while True:
        time.sleep(600)
        import psutil
        print('=== still running', time.strftime('%H:%M:%S'), flush=True)
        for p in psutil.process_iter(['pid', 'ppid', 'name', 'cmdline', 'create_time', 'cpu_times']):
            c = ' '.join(p.info['cmdline'] or [])
            if 'chudware' in (p.info['name'] or '').lower() or 'python' in (p.info['name'] or '').lower():
                t = p.info['cpu_times']; print(p.info['pid'], p.info['ppid'], p.info['name'], f"age {time.time()-p.info['create_time']:.0f}s cpu {t.user+t.system if t else 0:.0f}s", c[:200], flush=True)
                if 'execnet' in c or 'pytest' in c:
                    r = subprocess.run([sys.executable, '-m', 'py_spy', 'dump', '--pid', str(p.info['pid'])], capture_output=True, text=True, errors='replace')
                    print((r.stdout or r.stderr)[:6000], flush=True)
threading.Thread(target=dump, daemon=True).start()
import tempfile
from pathlib import Path
env, box, runtime = os.environ.copy(), Path(tempfile.mkdtemp(prefix='chudware-test-lite-')), Path('build/windows-occt/bin').resolve()
env.update(CHUDWARE_INSTANCE_KEY=f'test-lite-{os.getpid()}-{time.time_ns()}', CHUDWARE_LIBCHUDWARE=str(runtime / 'libchudware.dll'),
           CHUDWARE_HOSTD_BIN=str(runtime / 'chudware-hostd.exe'), OPENBLAS_NUM_THREADS='1', MKL_NUM_THREADS='1',
           CTEST_PARALLEL_LEVEL='2', CHUDWARE_SIM_THREADS='2', OMP_NUM_THREADS='2')
for key, directory in {'HOME': 'home', 'USERPROFILE': 'home', 'APPDATA': 'data', 'XDG_DATA_HOME': 'data', 'XDG_CONFIG_HOME': 'config',
                       'XDG_CACHE_HOME': 'cache', 'XDG_RUNTIME_DIR': 'run', 'CHUDWARE_CACHE_ROOT': 'agent-cache',
                       'CHUDWARE_SUBAGENTS_DIR': 'subagents', 'CHUDWARE_ECAD_LIB_DIR': 'ecad', 'CHUDWARE_HANDOFF_DIR': 'handoff',
                       'CHUDWARE_BOX_MIRROR_DIR': 'box-mirror', 'CHUDWARE_REVENG_DIR': 'reveng', 'CHUDWARE_MFG_STATE_DIR': 'manufacturing'}.items():
    (box / directory).mkdir(exist_ok=True); env[key] = str(box / directory)
r = subprocess.run([sys.executable, '-X', 'utf8', '-m', 'pytest', '-v', '-rfE', '--tb=short', '-n', '2', '--dist', 'loadfile',
                    '--timeout=420', '--timeout-method=thread', '--durations=25', *files], env=env)
sys.exit(r.returncode)
