"""probe_fix.py: draw as _fea_frames does, with the product's own functions."""
import ctypes,sys,os,time,faulthandler
faulthandler.enable(); sys.path.insert(0,'.')
import pyvista as pv
k=ctypes.WinDLL('kernel32');k.GetModuleHandleW.restype=ctypes.c_void_p
from services.mcp import cad_animation_tools as a
s=pv.Sphere().cast_to_unstructured_grid().extract_surface(algorithm="dataset_surface"); s.extract_feature_edges(30)
L=lambda: bool(k.GetModuleHandleW('opengl32.dll'))
print('before',L(),'driver',a._has_opengl_driver(),'after',L())
from services.installer import tool_setup
print('mesa',tool_setup.managed('mesa','opengl32.dll'))
a._prepare_opengl()
for i in range(2):
    t=time.time();p=pv.Plotter(off_screen=True,window_size=[160,120])
    try: a._require_opengl(p.render_window)
    except ValueError as e: print('refused:',e); sys.exit(0)
    p.add_mesh(pv.Sphere(),color='red');im=p.screenshot(None,return_img=True);print(im.std(),time.time()-t)
print([l for l in p.render_window.ReportCapabilities().splitlines() if 'renderer string' in l],flush=True)
