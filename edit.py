# edit.py [name ...] : cut segments to the music, then join. A segment: file, start, source seconds, length in the ad, crop (x,y,w) , caption
import subprocess,sys,json
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
from common import T,FF
SEG=json.loads((T/'cut.json').read_text()); (T/'seg').mkdir(exist_ok=True); (T/'out').mkdir(exist_ok=True)
def one(i):
    s=SEG[i]; o=T/'seg'/f'{i:02d}.mkv'; n=round(s['end']*30)-round(s['at']*30); k=(n/30)/s['src']
    f=f"[0:v]trim={s['in']}:{s['in']+s['src']},setpts=(PTS-STARTPTS)*{k},fps=30"
    if 'crop' in s: x,y,w=s['crop']; f+=f",crop={w}:{int(w*9/16)//2*2}:{x}:{y}"
    f+=f",scale=1920:1080:flags=lanczos,tpad=stop_mode=clone:stop_duration=3,setsar=1"
    if s.get('push'):
        f+=f",scale=3840:2160:flags=bicubic,zoompan=z='1+{s['push']-1:.3f}*on/{n}':x='iw/2-iw/zoom/2':y='ih/2-ih/zoom/2':d=1:s=1920x1080:fps=30"
    f+=',format=yuv420p'
    a=['-i',str(T/'footage'/f"{s['f']}.mkv")]
    if s.get('cap'):
        d=n/30; a+=['-loop','1','-framerate','30','-t',str(d+1),'-i',str(T/'captions'/f"{s['cap']}.png")]
        f+=f"[v];[1:v]format=rgba"+(",fade=t=in:st=0:d=0.35:alpha=1" if s.get('capin',True) else '')+"[c];[v][c]overlay=format=auto,format=yuv420p"
    f+='[o]'
    subprocess.run([FF,'-hide_banner','-loglevel','error','-y',*a,'-filter_complex',f,'-map','[o]','-frames:v',str(n),'-r','30','-c:v','h264_nvenc','-preset','p5','-cq','15',str(o)],check=True); return n
with ThreadPoolExecutor(2) as p: N=list(p.map(one,range(len(SEG))))
(T/'seg/list.txt').write_text(''.join(f"file '{i:02d}.mkv'\n" for i in range(len(SEG)))); tot=sum(N)/30; print('length',tot)
subprocess.run([FF,'-hide_banner','-loglevel','error','-y','-f','concat','-i',str(T/'seg/list.txt'),'-i',str(T/'music.flac'),'-map','0:v','-map','1:a','-vf',f'fade=t=out:st={tot-.8}:d=0.8','-af',f'afade=t=out:st={tot-1.5}:d=1.5','-t',str(tot),'-c:v','h264_nvenc','-preset','p7','-cq','19','-pix_fmt','yuv420p','-c:a','aac','-b:a','192k','-ac','2','-movflags','+faststart',str(T/'out/trailer.mp4')],check=True)
