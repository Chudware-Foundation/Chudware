import concurrent.futures as cf, glob, re, subprocess, sys, time
exe = sys.argv[1]
names = [l for l in subprocess.run([exe, '-ltc'], capture_output=True, text=True, encoding='utf-8').stdout.splitlines()
         if l.strip() and not l.startswith(('[doctest]', '==='))]
cdb = next(iter(glob.glob(r'C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe')), None)
print(len(names), 'cases; cdb', cdb, flush=True)
def run(name):
    t = time.time()
    p = subprocess.Popen([exe, '-tc=' + re.sub(r'[,\\]', '?', name)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        out = p.communicate(timeout=90)[0]
        return name, p.returncode, time.time() - t, out.decode('utf-8', 'replace') if p.returncode else ''
    except subprocess.TimeoutExpired:
        text = ''
        if cdb:
            for _ in range(2):
                text += subprocess.run([cdb, '-p', str(p.pid), '-pv', '-c', '.lines; !runaway; ~*kn 40; q'], capture_output=True).stdout.decode('utf-8', 'replace')[-9000:]
        p.kill()
        return name, 'HANG', time.time() - t, text
bad = 0
with cf.ThreadPoolExecutor(3) as pool:
    for name, code, took, text in pool.map(run, names):
        if code or took > 10: print(f'{took:7.1f}s {code} {name}', flush=True)
        if code: bad += 1; print(text[-20000:], flush=True)
print('bad', bad); sys.exit(bool(bad))
