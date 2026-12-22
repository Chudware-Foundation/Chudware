# trailer cards: the app's own tesseract math, spinning, with Rubik type. usage: cards.py KIND SECONDS HEX [preview_t]
import sys, math, subprocess, importlib.util
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter, ImageFont
from common import T,FF,REPO as R
sp=importlib.util.spec_from_file_location('ml',R/'assets/make_logo.py'); ml=importlib.util.module_from_spec(sp); sp.loader.exec_module(ml)
W,H=1920,1080; BG=(12,14,12)
F=lambda n,s:ImageFont.truetype(str(R/f'assets/fonts/Rubik-{n}.ttf'),s)
ease=lambda x:1-(1-max(0,min(1,x)))**3
mix=lambda a,b,t:tuple(int(a[i]+(b[i]-a[i])*t) for i in range(3))
def mark(d,cx,cy,r,th,col,a):
    d4,d3,dep,sc=ml._FIT; P=[]
    for v in ml._VERTS:
        q=ml._rotate4(v,th); k=d4/(d4-q[3]); c=ml._camera((q[0]*k,q[1]*k,q[2]*k)); k2=d3/(d3+c[2])*sc; P.append((cx+c[0]*k2*r,cy-c[1]*k2*r,c[2]/dep))
    for i,j in sorted(ml._EDGES,key=lambda e:-(P[e[0]][2]+P[e[1]][2])):
        n=(1-(P[i][2]+P[j][2])/2)/2; w=r*(.035+.045*n); c=mix(BG,col,a*(.38+.62*n)); d.line([P[i][:2],P[j][:2]],fill=c,width=max(1,int(w)))
        for p in (P[i],P[j]): d.ellipse([p[0]-w/2,p[1]-w/2,p[0]+w/2,p[1]+w/2],fill=c)
def text(d,y,s,f,col,a,dy=0):
    d.text((W/2,y+dy),s,font=f,fill=mix(BG,col,a),anchor='mm')
def frame(kind,t,dur,col):
    im=Image.new('RGB',(W*2,H*2),BG); d=ImageDraw.Draw(im); a=ease(t/.7)
    if kind=='intro': mark(d,W,H,360*(.8+.2*a),t*1.15,col,a)
    else: mark(d,W,H*.62,250*(.85+.15*a),t*.9,col,a)
    im=im.resize((W,H),Image.LANCZOS); g=im.filter(ImageFilter.GaussianBlur(28)); im=Image.blend(im,Image.composite(g,im,Image.new('L',(W,H),255)),.0) if False else __import__('PIL.ImageChops',fromlist=['x']).add(im,g.point(lambda v:int(v*.55)))
    d=ImageDraw.Draw(im)
    if kind=='outro':
        for y,s,f,c,t0 in ((620,'Chudware',F('Bold',132),(240,234,220),.35),(728,'Free, open-source CAD.',F('Medium',46),(183,179,169),.7),(850,'Get it on the Microsoft Store',F('SemiBold',38),(255,138,61),1.1),(910,'chudware.com',F('Regular',32),(133,133,127),1.3)):
            b=ease((t-t0)/.6); 
            if b>0: text(d,y,s,f,c,b,(1-b)*18)
    return im
if __name__=='__main__':
    k,dur,col=sys.argv[1],float(sys.argv[2]),tuple(int(sys.argv[3][i:i+2],16) for i in (0,2,4))
    (T/'out').mkdir(exist_ok=True)
    if len(sys.argv)>4: frame(k,float(sys.argv[4]),dur,col).save(T/'out'/f'{k}.png'); sys.exit()
    p=subprocess.Popen([FF,'-hide_banner','-loglevel','error','-y','-f','rawvideo','-pix_fmt','rgb24','-s',f'{W}x{H}','-r','30','-i','-','-c:v','h264_nvenc','-cq','14','-pix_fmt','yuv420p',str(T/'footage'/f'{k}.mkv')],stdin=subprocess.PIPE)
    for i in range(int(dur*30)): p.stdin.write(frame(k,i/30,dur,col).tobytes())
    p.stdin.close(); p.wait()
