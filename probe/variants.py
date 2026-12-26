"""variants.py OCL_SRC BOOST: build the probe in many ways and say which hang."""
import concurrent.futures as cf, glob, os, subprocess, sys
src, boost = map(os.path.abspath, sys.argv[1:3])
here = os.path.dirname(os.path.abspath(__file__))
dirs = ['geo', 'cutters', 'algo', 'dropcutter', 'common']
files = [f'{src}/ocl.cpp'] + [f for d in dirs for f in glob.glob(f'{src}/{d}/*.cpp')] + [f'{here}/weave_probe.cpp']
os.makedirs('w/gen', exist_ok=True); open('w/gen/version_string.hpp', 'w').write('#pragma once\n#define VERSION_STRING "x"\n')
inc = [f'/I{src}'] + [f'/I{src}/{d}' for d in dirs] + [f'/I{boost}', f'/I{os.path.abspath("w/gen")}', '/DBOOST_ALL_NO_LIB', '/w', '/nologo', '/EHsc', '/std:c++17', '/MD', '/Zc:__cplusplus']
rel = ['/O2', '/Ob2', '/DNDEBUG', '/openmp']
def objs(tag, flags):
    d = os.path.abspath(f'w/{tag}'); os.makedirs(d, exist_ok=True)
    r = subprocess.run(['cl', '/c', '/MP3', *inc, *flags, f'/Fo{d}\\', *files], capture_output=True, text=True, errors='replace')
    if r.returncode: print(tag, 'BUILD', r.stdout[-600:])
    return {os.path.basename(f)[:-4]: f'{d}\\{os.path.basename(f)[:-4]}.obj' for f in files}
def run(tag, obj, extra=()):
    exe = os.path.abspath(f'w/{tag}.exe')
    r = subprocess.run(['link', '/nologo', f'/OUT:{exe}', *extra, *obj.values()], capture_output=True, text=True, errors='replace')
    if r.returncode: print(tag, 'LINK', r.stdout[-400:]); return
    r = subprocess.run([exe], capture_output=True, text=True, errors='replace')
    out = (r.stdout + r.stderr).strip().splitlines()
    print(f'{tag:28} exit {r.returncode}', ' | '.join(out[:4])[:700], flush=True)
group = sys.argv[3]
def one(tag, flags, extra=()): run(tag, objs(tag, flags), extra)
if group == 'plain':
    one('release', rel); one('asserts', ['/O2', '/Ob2', '/openmp'])
elif group == 'optimizer':
    one('nossa', rel + ['/d2SSAOptimizer-']); one('ob1', ['/O2', '/Ob1', '/DNDEBUG', '/openmp'])
elif group == 'asan':
    one('asan', rel + ['/fsanitize=address', '/Zi', '/FS', '/Fdw/asan.pdb'], ['/INCREMENTAL:NO', '/DEBUG'])
    one('noopenmp', rel[:3])
elif group == 'files':
    base, off = objs('release', rel), objs('od', ['/Od', '/DNDEBUG', '/openmp'])
    run('od', off)
    for name in ('simple_weave', 'weave', 'waterline', 'fiber', 'interval', 'batchpushcutter'):
        run(f'only_{name}_at_Od', {**base, name: off[name]})
        run(f'only_{name}_at_O2', {**off, name: base[name]})
elif group == 'flags':
    base = objs('release', rel)
    def weave(tag, flags):
        global files
        keep, files = files, [f for f in files if os.path.basename(f) == 'weave.cpp']
        o = objs(tag, flags); files = keep
        run(tag, {**base, **o})
    n = ['/DNDEBUG', '/openmp']
    weave('O2_listing', ['/O2', '/Ob2', *n, '/FAs', '/Faweave.asm'])
    weave('O1', ['/O1', *n]); weave('O2_Ob0', ['/O2', '/Ob0', *n]); weave('Ob2_no_g', ['/Ob2', '/Oi', '/Ot', *n])
    weave('Os', ['/O2', '/Os', *n]); weave('no_intrin', ['/O2', '/Oi-', *n])
    weave('no_strict', ['/O2', '/d2FH4-', *n]); weave('guard', ['/O2', '/GS-', *n])
    weave('reducedopt', ['/O2', '/d2ReducedOptimizeHugeFunctions', *n]); weave('novec', ['/O2', '/d2Qvec-', *n]); weave('noslp', ['/O2', '/d2Qslp-', *n])
    text = open('weave.asm', encoding='utf-8', errors='replace').read()
    at = text.find('?face_traverse@Weave@weave@ocl@@'); at = text.index('PROC', at)
    print('LISTING'); print(text[at-200:text.index('ENDP', at)])
