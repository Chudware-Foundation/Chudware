# caption strips: white Rubik with a teal rule, transparent
from PIL import Image,ImageDraw,ImageFont
from pathlib import Path
from common import T,REPO
(T/'captions').mkdir(exist_ok=True)
F=ImageFont.truetype(str(REPO/'assets/fonts/Rubik-Bold.ttf'),76); S=ImageFont.truetype(str(REPO/'assets/fonts/Rubik-Medium.ttf'),30)
for n,t,s in (('model','Model it.','Real solid parts, feature by feature'),('build','Build the rest.','Gears, housings, whatever you need'),('asm','Put it together.','Six parts, one gearbox'),('spin','See it move.','A 4:1 planetary gearbox, turning'),('fea','Stress it.','Bending exaggerated so you can see it'),('draw','Draw it.','One click.'),('cam','Cut it.','Toolpaths and G-code, simulated first')):
    im=Image.new('RGBA',(1920,1080),(0,0,0,0)); g=Image.new('L',(1,1080),0)
    for y in range(1080): g.putpixel((0,y),int(min(235,max(0,(y-740)/200)**1.3*235)))
    h=Image.new('L',(1920,1))
    for x in range(1920): h.putpixel((x,0),int(255*(1-.8*min(1,max(0,(x-800)/600)))))
    m=__import__('PIL.ImageChops',fromlist=['x']).multiply(g.resize((1920,1080)),h.resize((1920,1080))); im=Image.new('RGBA',(1920,1080),(12,14,12,255)); im.putalpha(m)
    d=ImageDraw.Draw(im); d.rectangle((110,900,118,1010),fill=(66,236,206,255)); d.text((148,892),t,font=F,fill=(240,234,220,255)); d.text((151,980),s,font=S,fill=(255,138,61,255)); im.save(T/'captions'/f'{n}.png')
