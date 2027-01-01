# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 the OpenRAC contributors
"""The reporter in Blackwater City (infobots[5], 026) made 16:9: the movie as it is, and to its right
what its camera would have seen of Rilgar's plaza, drawn from the game's level, in the movie's light,
lines and snow. All of it is added at the right: the soldier and the creature come in at the left, where
the movie has only what it shows of them.

    python3 blackwater.py 'infobots[5].bik' level_05.xlv 026_wide.mp4
    python3 ../bik_to_xmv.py 'infobots[5].bik' 026.bin 026.xmv --picture 026_wide.mp4
"""
import subprocess,sys
import numpy as np,cv2
from level_view import Level

W,H,S,SR=1008,720,0,336; T=W+SR; 
CAMERA=np.array([ 1.66976736e+00,  9.60709852e-02, -9.07526277e-02, -3.19658790e+02,  1.19825006e+02, -1.70347191e+02,  8.23530836e+02,  9.07869637e+02])  # turn (Rodrigues), move, focal lengths down and across: solved from the plaza (level 5)

def background(movie):
    """What stands still: the middle value of every thirteenth frame of the shot."""
    r=subprocess.run(['ffmpeg','-loglevel','error','-i',movie,'-vf','select=between(n\\,120\\,900)*not(mod(n\\,13))','-vsync','0','-f','rawvideo','-pix_fmt','bgr24','-'],capture_output=True).stdout
    return np.median(np.frombuffer(r,'u1').reshape(-1,H,W,3),0).astype('f4')

def view(level,plate):
    """The level from the movie's camera, the movie's width and SR more at each side; what small difference is
    left is taken out by lining its edges up with the movie's, each half by itself. From the movie's left edge on."""
    L=Level(level,W+2*SR,H); R,_=cv2.Rodrigues(CAMERA[:3]); a,_=L.view(-R.T@CAMERA[3:6],R,(CAMERA[7],CAMERA[6]),cx=W/2+SR,cy=H/2); r=a[...,::-1].copy()
    P=np.zeros_like(r); P[:,SR:SR+W]=plate.astype('u1')
    def edges(i):
        g=cv2.GaussianBlur(cv2.cvtColor(i,cv2.COLOR_BGR2GRAY),(0,0),2.2).astype('f4'); return cv2.normalize(cv2.magnitude(cv2.Sobel(g,cv2.CV_32F,1,0),cv2.Sobel(g,cv2.CV_32F,0,1))**.5,None,0,1,cv2.NORM_MINMAX)
    def lined_up(a,b,holes):
        m=np.zeros(r.shape[:2],'u1'); m[:,SR+a+6:SR+b-6]=255
        for x0,y0,x1,y1 in holes: cv2.rectangle(m,(SR+x0,y0),(SR+x1,y1),0,-1)
        _,M=cv2.findTransformECC(edges(P),edges(r),np.eye(3,dtype='f4'),cv2.MOTION_HOMOGRAPHY,(3,300,1e-7),m,5)
        return cv2.warpPerspective(r,M,(r.shape[1],H),flags=cv2.INTER_LINEAR|cv2.WARP_INVERSE_MAP,borderMode=cv2.BORDER_REPLICATE)[:,SR:].astype('f4')
    left=lined_up(0,300,((250,20,320,345),(90,240,300,455))); out=lined_up(590,W,((590,100,835,720),(835,0,985,575),(690,20,775,130),(980,320,1008,425)))
    out[:,:W//2]=left[:,:W//2]; return out

plate=None; base=None; lines=None; still=None
def design(c): c=c/255; return np.concatenate([c,c**2,np.ones(c.shape[:-1]+(1,),'f4')],-1)
def prepare(movie,level):
    global plate,base,lines,still
    plate=background(movie); wide=view(level,plate)
    # the lamp post the movie's edge cuts: the near one's shape, by its height over the horizon
    hy=276.6; k=(415-hy)/(567-hy); spr=plate[:,820:1008].copy(); mt=np.zeros((H,188),'f4')
    cv2.fillPoly(mt,[np.array([(85,0),(129,0),(122,365),(145,373),(147,565),(110,567),(20,546),(37,372),(62,363)],'i4')],1.0,cv2.LINE_AA)
    spr=cv2.GaussianBlur(spr,(1,0+9),0)
    x0=S+985-20*k-4; M=np.array([[k,0,x0],[0,k,415-567*k]],'f4'); sp=cv2.warpAffine(spr,M,(T,H),flags=cv2.INTER_AREA); sm=cv2.warpAffine(mt,M,(T,H),flags=cv2.INTER_LINEAR)
    top=int(415-567*k)+3
    for y in range(top+1): sp[y]=sp[top+1]; sm[y]=sm[top+1]
    # the level's light to the movie's, by what both show at the edges (each side its own)
    pl=cv2.GaussianBlur(plate,(1,25),0); A={}
    c0=np.r_[np.arange(0,80),np.arange(330,440)]; r_=wide[:,c0].reshape(-1,3); p_=pl[:,c0].reshape(-1,3); ok=np.ones(len(r_),bool)
    for _ in range(15): C,*_=np.linalg.lstsq(design(r_[ok]),p_[ok],rcond=None); e=np.abs(design(r_)@C-p_).max(1); ok=e<max(12,np.median(e)*2)
    print('alike %.2f left over %.1f'%(ok.mean(),e[ok].mean()))
    base=np.clip(design(wide)@C,0,255)
    base=base*(1-sm[...,None])+sp*sm[...,None]
    # the television's lines stand still: each row's light against the rows round it, over the whole width
    # (from the movie's last columns alone they went missing beside the kerb's end, but for a few)
    lum=plate.sum(-1); near=cv2.blur(lum,(1,7)); near=cv2.blur(near,(1,7)); ok=near>90
    lines=np.nanmedian(np.where(ok,lum/np.maximum(near,1),np.nan),1)
    # and what is left at the join between the movie and the level, by height, smoothly
    E=slice(W-36,W); F=cv2.blur(plate[:,E],(5,15)); B=cv2.blur(base[:,S+E.start:S+E.stop],(5,15))
    w=(np.abs(F-B).max(-1)<34).astype('f4')+1e-3
    c=np.array([(F[...,j]*w).sum()/(B[...,j]*w).sum() for j in range(3)])
    g=(F.sum(-1)*w).sum(1)/((B*c).sum(-1)*w).sum(1); have=(w>.5).sum(1)>12
    g=np.interp(np.arange(H),np.flatnonzero(have),np.clip(g,.7,1.4)[have]).astype('f4'); g=cv2.GaussianBlur(g[:,None],(1,0+61),14)
    base[:,S+W:]=base[:,S+W:]*c*g[:,:,None]*lines[:,None,None]
    still=np.zeros((H,W),bool); still[:,600:]=True; still&=plate.min(-1)>18

def light(f):
    """This frame against the still picture, by all of the right half that stands still: its colours (a part of
    the picture's and some light of its own: the snow's), then row by row, and how much snow there is."""
    x=plate[still]; y=f[still]; a=np.ones(3,'f4'); b=np.zeros(3,'f4'); rough=np.zeros(3,'f4')
    for j in range(3):
        u,v=x[::5,j],y[::5,j]; ok=np.ones(len(u),bool)
        for _ in range(3):
            (a[j],b[j]),*_=np.linalg.lstsq(np.stack([u[ok],np.ones(ok.sum(),'f4')],1),v[ok],rcond=None)
            e=np.abs(u*a[j]+b[j]-v); ok=e<max(4,3*np.median(e))
        rough[j]=np.median(e)*1.48
    want=plate*a+b
    q=np.nanmedian(np.where(still[...,None],f/np.maximum(want,4),np.nan)[:,600:],1)
    bad=~np.isfinite(q).all(1)|(np.abs(q[:,0]-q[:,1])>.2)|(np.abs(q[:,2]-q[:,1])>.2)  # (the name's band)
    bad=cv2.dilate(bad.astype('u1')[:,None],np.ones((9,1),'u1'))[:,0]>0
    row=np.ones(H,'f4') if bad.all() else np.interp(np.arange(H),np.flatnonzero(~bad),q.mean(1)[~bad]).astype('f4')
    row=np.clip(row,.9,1.12)  # (where somebody stands before most of it, it would be their light)
    return a,b,row,rough

def wider(f,n):
    o=np.empty((H,T,3),'f4'); o[:,S:S+W]=f; rng=np.random.default_rng(n)
    a,b,row,rough=light(f); sd=np.sqrt(np.maximum(rough**2-2.2**2,0))
    out=(base[:,S+W:]*a+b)*row[:,None,None]
    nz=cv2.blur(rng.normal(0,1,out.shape).astype('f4'),(2,1)); out=out+nz/nz.std()*sd
    # what is written over the whole width (the name's band)
    ed=f[:,-8:-2].mean(1); inb=(ed[:,0]>ed[:,1]*1.35)&(ed[:,0]>60)&(np.arange(H)>600)
    if inb.sum()>12: out[inb]=ed[inb][:,None]
    o[:,S+W:]=out
    # a soft join
    for x in range(6):
        t=(x+1)/7
        for a,b in ((S+W-1-x,S+W),): o[:,a]=o[:,a]*t+o[:,b]*(1-t)*1.0 if np.abs(o[:,a]-o[:,b]).mean()<25 else o[:,a]
    return np.clip(o,0,255)
def card(f):
    P=SR//2; o=np.zeros((H,T,3),'f4'); o[:,P:P+W]=f; t=np.linspace(1,0,150)[None,:,None]
    o[:,P:P+150]*=t[:,::-1]**.7; o[:,P+W-150:P+W]*=t**.7; return o
def noise_only(f):
    """The television's snow at the end, which the HD movie has in 16:9 already, black over and under it."""
    return f[:84].max()<24 and f[-84:].max()<24 and f[200:520].mean()>12

off=False
def frame(f,n):
    global off
    if off and not noise_only(f):  # the set switched off: a star in the middle of the screen
        o=np.zeros((H,T,3),'f4'); o[:,SR//2:SR//2+W]=f; return o
    if noise_only(f): off=True; return cv2.resize(f[91:629],(T,H),interpolation=cv2.INTER_LINEAR)
    if n>900 and np.corrcoef(cv2.resize(f,(126,90),interpolation=cv2.INTER_AREA).ravel(),cv2.resize(plate,(126,90),interpolation=cv2.INTER_AREA).ravel())[0,1]<.3:
        return cv2.resize(f,(T,H),interpolation=cv2.INTER_LINEAR)  # snow over the whole of it
    return card(f) if n<59 else wider(f,n)

if __name__=='__main__':
    movie,level,out=sys.argv[1:4]; prepare(movie,level)
    rd=subprocess.Popen(['ffmpeg','-loglevel','error','-i',movie,'-f','rawvideo','-pix_fmt','bgr24','-'],stdout=subprocess.PIPE)
    wr=subprocess.Popen(['ffmpeg','-loglevel','error','-y','-f','rawvideo','-pix_fmt','bgr24','-s','%dx%d'%(T,H),'-r','30','-i','-','-vf','scale=1280:720:flags=lanczos,setsar=1','-c:v','libx264','-crf','8','-preset','veryfast','-pix_fmt','yuv444p',out],stdin=subprocess.PIPE)
    n=0
    while len(d:=rd.stdout.read(W*H*3))==W*H*3:
        wr.stdin.write(frame(np.frombuffer(d,'u1').reshape(H,W,3).astype('f4'),n).astype('u1').tobytes()); n+=1
    wr.stdin.close(); wr.wait(); print(n,'frames')
