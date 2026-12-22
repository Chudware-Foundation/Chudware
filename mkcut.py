import json,subprocess
from pathlib import Path
from PIL import Image
from common import T,FF; B=60/112
def steps(k,beats):
    p=subprocess.Popen([FF,'-hide_banner','-loglevel','error','-y','-f','rawvideo','-pix_fmt','rgb24','-s','1920x1080','-r','30','-i','-','-c:v','h264_nvenc','-cq','12','-pix_fmt','yuv420p',str(T/'footage'/f's_{k}.mkv')],stdin=subprocess.PIPE)
    L=[Image.open(T/'steps'/f'{k}_{i}.png').convert('RGB').crop((40,362,1311,1077)).resize((1920,1080),Image.LANCZOS) for i in range(len(beats))]; n=0; t=0
    for i,b in enumerate(beats):
        t+=b; end=round(t*B*30); j=0
        while n<end:
            im=L[i] if j>2 or i==0 else Image.blend(L[i-1],L[i],(j+1)/4); p.stdin.write(im.tobytes()); n+=1; j+=1
    p.stdin.close(); p.wait(); return n/30
a=4*B; bar=lambda x:round(x*a,4); # beats each modeling step stays on screen
D={k:steps(k,b) for k,b in (('planet',[2,2,2,3,3]),('ring',[1,1,1,1,3,1,1,3]),('sunb',[1]*6+[2]),('carrier',[1]*8+[4]))}
S=[]
def seg(f,at,end,i,src,**k): S.append(dict(f=f,at=bar(at),end=bar(end),**{'in':i},src=src,**k))
seg('intro',0,1,0,a)
seg('s_planet',1,4,0,D['planet'],cap='model')
seg('s_ring',4,7,0,D['ring'],cap='build')
seg('s_sunb',7,9,0,D['sunb'],cap='build',capin=False)
seg('s_carrier',9,12,0,D['carrier'],cap='build',capin=False)
seg('asm',12,15,0,7.44,crop=[395,365,1120],cap='asm')
seg('spin',15,18,0,6.26,crop=[395,365,1120],push=1.12,cap='spin')
seg('fea4',18,18.75,1.0,3.0,cap='fea')
seg('fea4',18.75,21,76.6,4.8,crop=[345,325,1250],push=1.1,cap='fea',capin=False)
seg('draw',21,21.5,0,.25,crop=[40,215,1440],cap='draw')
seg('draw',21.5,23,.3,3.2,crop=[40,215,1440],cap='draw',capin=False)
seg('cam1',23,23.5,2.0,1.07,crop=[345,335,1250],cap='cam')
seg('cam2',23.5,25,4,58,crop=[345,335,1250],cap='cam',capin=False)
S.append(dict(f='outro',at=bar(25),end=62.4,**{'in':0},src=62.4-bar(25)))
(T/'cut.json').write_text(json.dumps(S,indent=0)); print(D,[ (s['f'],s['at']) for s in S])
