# original track, synthesised here: 112 BPM, D minor, ~62 s, stereo
import numpy as np, wave
SR=48000; BPM=112; B=60/BPM; BARS=28; N=int((BARS*4*B+2.5)*SR); L=np.zeros(N); R=np.zeros(N); rng=np.random.default_rng(4)
f=lambda m:440*2**((m-69)/12)
def add(x,t,g=1,pan=0):
    i=int(t*SR); x=x[:max(0,N-i)]; L[i:i+len(x)]+=x*g*np.cos((pan+1)*np.pi/4); R[i:i+len(x)]+=x*g*np.sin((pan+1)*np.pi/4)
def lp(x,c):
    X=np.fft.rfft(x); q=np.fft.rfftfreq(len(x),1/SR); return np.fft.irfft(X/(1+(q/c)**4)**.5,len(x))
def hp(x,c):
    X=np.fft.rfft(x); q=np.fft.rfftfreq(len(x),1/SR); return np.fft.irfft(X*(q/c)**2/(1+(q/c)**4)**.5,len(x))
def t_(d): return np.arange(int(d*SR))/SR
def saw(fr,t,ph=0): 
    x=np.zeros_like(t); 
    for k in range(1,28):
        if fr*k<15000: x+=np.sin(2*np.pi*fr*k*t+ph*k)/k
    return x*.6
def kick(): t=t_(.42); return np.sin(2*np.pi*(46*t+ (150-46)/28*(1-np.exp(-28*t))))*np.exp(-7.5*t)+.25*np.exp(-300*t)
def clap(): t=t_(.28); n=hp(rng.normal(size=len(t)),1100); e=sum(np.exp(-90*np.clip(t-d,0,9))*(t>=d) for d in (0,.011,.022))*.35+np.exp(-19*t)*.6; return lp(n*e,8500)*.5
def hat(o=0): t=t_(.22 if o else .06); return hp(rng.normal(size=len(t)),7500)*np.exp(-(16 if o else 70)*t)*.35
CH=[(50,[62,65,69,72]),(46,[62,65,70,74]),(53,[60,65,69,72]),(48,[60,64,67,72])]   # Dm7 Bb F C
K,C,H,O=kick(),clap(),hat(),hat(1); duck=np.ones(N)
for bar in range(BARS):
    T=bar*4*B; root,ch=CH[bar%4]; intro=bar<4; drop=4<=bar<12; brk=12<=bar<15; big=15<=bar<25; out=bar>=25
    t=t_(4*B+.3); env=np.minimum(1,t/.25)*np.minimum(1,(t[-1]-t)/.3)
    cut=700+bar*130 if intro else 1500 if drop else 1000+(bar-12)*900 if brk else 3000 if big else 1400
    for j,m in enumerate(ch):
        for dt,p in ((-.07,-.7),(.06,.7)): add(lp(saw(f(m+dt),t,j+p),cut)*env,T,.055,p)
    if drop or big:
        for s in range(8):
            t=t_(B/2*.92); b=lp(saw(f(root-12),t),420+260*(s%2))*np.exp(-3*t)+.7*np.sin(2*np.pi*f(root-12)*t)*np.exp(-2*t); add(b,T+s*B/2,.27)
        for s in range(4):
            add(K,T+s*B,.72); i=int((T+s*B)*SR); q=t_(B*.8); duck[i:i+len(q)]=np.minimum(duck[i:i+len(q)],.35+.65*np.minimum(1,q/(B*.55)))
        for s in (1,3): add(C,T+s*B,.5,.05)
        for s in range(16 if big else 8): add(H,T+s*(B/4 if big else B/2),.3 if s%2 else .18,.25)
        if big:
            for s in range(4): add(O,T+(s+.5)*B,.28,-.2)
    if not out:
        pat=[0,2,1,3,2,1,3,2]*2
        for s in range(16):
            if intro and s%2: continue
            t=t_(.5); m=ch[pat[s]]+12; x=(np.sin(2*np.pi*f(m)*t)+.35*np.sin(4*np.pi*f(m)*t)+.12*np.sin(6*np.pi*f(m)*t))*np.exp(-9*t)*np.minimum(1,t/.003)
            for d,g in ((0,1),(.75*B,.38),(1.5*B,.16)): add(x,T+s*B/4+d,g*(.11 if big else .085),(-.5 if s%2 else .5)*(1 if d==0 else -1))
    if bar in (3,14):
        t=t_(4*B); x=hp(rng.normal(size=len(t)),900)*(t/t[-1])**2.6; add(x,T,.16); 
        for s in range(16): add(C,T+s*B/4,.05+.02*s)
    if bar in (4,15,25):
        t=t_(2.6); add(hp(rng.normal(size=len(t)),2500)*np.exp(-2*t),T,.17); add(np.sin(2*np.pi*(38*t+12*(1-np.exp(-5*t))))*np.exp(-2.2*t),T,.6)
def rev(x,s):
    n=int(1.6*SR); q=np.random.default_rng(s).normal(size=n)*np.exp(-4.5*np.arange(n)/SR); q=lp(q,5000); M=len(x)+n; return np.fft.irfft(np.fft.rfft(x,M)*np.fft.rfft(q,M),M)[:len(x)]*.012
l=L*duck; r=R*duck; l,r=l+rev(l,1),r+rev(r,2); l,r=hp(l,28),hp(r,28)
m=max(abs(l).max(),abs(r).max()); l,r=np.tanh(1.9*l/m*1.1),np.tanh(1.9*r/m*1.1)
fade=np.ones(N); k=int(3*SR); fade[-k:]=np.linspace(1,0,k)**1.5; o=np.stack([l*fade,r*fade],1); o*=.89/abs(o).max()
w=wave.open('music.wav','wb'); w.setnchannels(2); w.setsampwidth(2); w.setframerate(SR); w.writeframes((o*32767).astype('<i2').tobytes()); print(N/SR,'s','bar',4*B,'drop',16*B,'break',48*B,'big',60*B,'out',100*B)
