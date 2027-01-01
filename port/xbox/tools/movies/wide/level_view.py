# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 the OpenRAC contributors
"""A level file of the port (make_levels.py's level_NN.xlv) drawn off screen from any camera, with its
depth: what a movie filmed in that level does not show at its sides. Needs numpy and moderngl (EGL)."""
import struct
import numpy as np, moderngl

def load(p):
    b=open(p,'rb').read(); v=struct.unpack_from('<I',b,4)[0]; n=['tex','vert','idx','mesh','sub','inst','col','cls','skin','occ','pvs']
    H={k:struct.unpack_from('<II',b,16+8*i) for i,k in enumerate(n)}
    g=lambda k,dt: np.frombuffer(b,dt,H[k][0],H[k][1])
    return b,dict(tex=g('tex',[('w','<u2'),('h','<u2'),('f','u1'),('fl','u1'),('p','<u2'),('o','<u4'),('n','<u4')]),
      vert=g('vert',[('p','<f4',3),('c','<u4'),('t','<f4',2)]),idx=g('idx','<u2'),mesh=g('mesh',[('f','<u4'),('n','<u4'),('c','<f4',4)]),
      sub=g('sub',[('fv','<u4'),('nv','<u4'),('fi','<u4'),('ni','<u4'),('t','<i2'),('a','u1'),('p','u1')]),cls=g('cls',[('id','<u4'),('m','<u4'),('s','<f4'),('sk','<u4')]))
def alpha(b,t):
    w,h=int(t['w']),int(t['h']); d=b[t['o']:t['o']+t['n']]
    if t['f']==5: return (np.frombuffer(d,'<u4',w*h)>>24).reshape(h,w).astype(int)
    if t['f']==2: return ((np.frombuffer(d,'<u2',w*h)>>12)*17).reshape(h,w).astype(int)
    if t['f']!=4: return None
    q=np.frombuffer(d,'u1',w*h).reshape(-1,16); a0=q[:,0].astype(int); a1=q[:,1].astype(int)
    P=np.zeros((len(q),8),int); P[:,0]=a0; P[:,1]=a1; m=a0>a1
    for i in range(1,7): P[m,i+1]=((7-i)*a0[m]+i*a1[m])//7
    for i in range(1,5): P[~m,i+1]=((5-i)*a0[~m]+i*a1[~m])//5
    P[~m,6]=0; P[~m,7]=255
    bits=np.zeros(len(q),np.uint64)
    for i in range(6): bits|=q[:,2+i].astype(np.uint64)<<np.uint64(8*i)
    out=np.zeros((h,w),int); bw=w//4
    for i in range(16):
        c=((bits>>np.uint64(3*i))&np.uint64(7)).astype(int); v=P[np.arange(len(q)),c]
        out[i//4::4,i%4::4]=v.reshape(h//4,bw)
    return out
def rgba(b,t):
    w,h=int(t['w']),int(t['h']); d=b[t['o']:t['o']+t['n']]
    if t['f']==5: return np.frombuffer(d,'u1',w*h*4).reshape(h,w,4)[...,[2,1,0,3]]
    if t['f'] in(1,2):
        v=np.frombuffer(d,'<u2',w*h).reshape(h,w).astype(int)
        return np.stack([(v>>11)*8,((v>>5)&63)*4,(v&31)*8,v*0+255],-1).astype('u1') if t['f']==1 else (np.stack([(v>>8)&15,(v>>4)&15,v&15,v>>12],-1)*17).astype('u1')
    if t['f']==6:
        pal=np.frombuffer(d,'u1',1024).reshape(256,4)[:,[2,1,0,3]]; return pal[np.frombuffer(d,'u1',w*h,1024).reshape(h,w)]
    st=8 if t['f']==3 else 16; q=np.frombuffer(d,'u1').reshape(-1,st); c=q[:,-8:]
    c0=c[:,0].astype(int)|c[:,1].astype(int)<<8; c1=c[:,2].astype(int)|c[:,3].astype(int)<<8
    f=lambda v: np.stack([(v>>11)*255//31,((v>>5)&63)*255//63,(v&31)*255//31],-1)
    p0,p1=f(c0),f(c1); P=np.stack([p0,p1,(2*p0+p1)//3,(p0+2*p1)//3],1)
    bits=c[:,4].astype(np.int64)|c[:,5].astype(np.int64)<<8|c[:,6].astype(np.int64)<<16|c[:,7].astype(np.int64)<<24
    o=np.zeros((h,w,4),'u1'); o[...,3]=255; bw=w//4
    for i in range(16):
        v=P[np.arange(len(q)),(bits>>(2*i))&3]; o[i//4::4,i%4::4,:3]=v.reshape(h//4,bw,3)
    if t['f']==4: o[...,3]=alpha(b,t)
    return o
VS='''#version 330
in vec3 p; in vec2 t; in vec4 c; uniform mat4 m; out vec2 uv; out vec4 col; out float d; void main(){gl_Position=m*vec4(p,1); uv=t; col=c; d=gl_Position.w;}'''
FS='''#version 330
in vec2 uv; in vec4 col; in float d; uniform sampler2D s; uniform int cut; uniform vec3 fogc; uniform vec2 fogr; uniform float fogm; layout(location=0) out vec4 o; layout(location=1) out float z;
void main(){ vec4 x=texture(s,uv); if(cut==1&&x.a<0.45) discard; vec3 k=min(x.rgb*col.rgb*2.0,vec3(1)); float f=clamp((d-fogr.x)/(fogr.y-fogr.x),0,1)*fogm; o=vec4(mix(k,fogc,f),1); z=d; }'''
class Level:
    def __init__(s,path,w=640,h=480,ms=4):
        s.ctx=moderngl.create_standalone_context(backend='egl'); c=s.ctx; s.prog=c.program(VS,FS); s.w,s.h=w,h
        b,D=load(path); H=lambda k: struct.unpack_from('<II',b,16+8*k)
        inst=np.frombuffer(b,[('m','<u4'),('k','u1'),('pad','u1',3),('M','<f4',16),('c','<f4',3),('r','<f4'),('dd','<f4'),('fc','<u4')],H(5)[0],H(5)[1]); col=np.frombuffer(b,'<u4',H(6)[0],H(6)[1])
        s.inst=inst; s.D=D; s.b=b; by={}
        V=D['vert']; I=D['idx']
        for i in inst:
            if i['m']>=len(D['mesh']): continue
            m=D['mesh'][i['m']]; M=i['M'].reshape(4,4); fc=int(i['fc']); at=0
            for q in range(m['f'],m['f']+m['n']):
                S=D['sub'][q]; nv,ni=int(S['nv']),int(S['ni'])//3*3; v=V[S['fv']:S['fv']+nv]
                cc=col[fc+at:fc+at+nv] if fc!=0xFFFFFFFF and fc+at+nv<=len(col) else v['c']; at+=nv
                if ni==0: continue
                p=v['p']@M[:3,:3]+M[3,:3]
                by.setdefault((int(i['k'])==3,int(S['t']),int(S['a'])),[]).append((p,v['t'],cc,I[S['fi']:S['fi']+ni].astype(np.int64)))
        s.draws=[]
        for key,L in sorted(by.items(),key=lambda x:not x[0][0]):
            off=0; P=[];T=[];C=[];X=[]
            for p,t,cc,ix in L: P.append(p);T.append(t);C.append(cc);X.append(ix+off);off+=len(p)
            P=np.concatenate(P).astype('f4');T=np.concatenate(T).astype('f4');C=np.concatenate(C).astype('<u4').view('u1').reshape(-1,4)[:,[2,1,0,3]].astype('f4')/255;X=np.concatenate(X).astype('u4')
            tex=None
            if key[1]>=0:
                try: o=rgba(b,D['tex'][key[1]]); tex=c.texture((o.shape[1],o.shape[0]),4,o.tobytes()); tex.build_mipmaps(); tex.filter=(moderngl.LINEAR_MIPMAP_LINEAR,moderngl.LINEAR); fl=int(D['tex'][key[1]]['fl']); tex.repeat_x=not fl&1; tex.repeat_y=not fl&2
                except Exception as e: pass
            if tex is None: tex=c.texture((1,1),4,b'\xff\xff\xff\xff')
            vb=c.buffer(np.hstack([P,T,C]).astype('f4').tobytes()); s.draws.append((key,tex,c.vertex_array(s.prog,[(vb,'3f 2f 4f','p','t','c')],c.buffer(X.tobytes()))))
        s.size(w,h,ms); s.fog=((0,0,0),(1e9,2e9),0.0)
    def size(s,w,h,ms=4):
        c=s.ctx; s.w,s.h=w,h; s.ms=c.framebuffer([c.renderbuffer((w,h),4,samples=ms),c.renderbuffer((w,h),1,samples=ms,dtype='f4')],c.depth_renderbuffer((w,h),samples=ms)) if ms else None
        s.fb=c.framebuffer([c.texture((w,h),4),c.texture((w,h),1,dtype='f4')],c.depth_renderbuffer((w,h)))
    def view(s,eye,R,f,cx=None,cy=None,near=0.3,far=3000):
        # R: rows = right, down, forward (a camera as OpenCV's); f in pixels (fx,fy)
        fx,fy=f if hasattr(f,'__len__') else (f,f); cx=s.w/2 if cx is None else cx; cy=s.h/2 if cy is None else cy
        K=np.array([[2*fx/s.w,0,2*cx/s.w-1,0],[0,-2*fy/s.h,1-2*cy/s.h,0],[0,0,(far+near)/(far-near),-2*far*near/(far-near)],[0,0,1,0]])
        def mat(e): E=np.eye(4); E[:3,:3]=R; E[:3,3]=-R@e; return (K@E).T.astype('f4').tobytes()
        t=s.ms or s.fb; t.use(); c=s.ctx; c.clear(0,0,0,1); c.enable(moderngl.DEPTH_TEST); s.prog['fogc'].value=s.fog[0]; s.prog['fogr'].value=s.fog[1]
        sky=True
        for key,tex,va in s.draws:
            if sky and not key[0]: c.clear(depth=1.0,color_mask=None) if False else s._cleardepth(t); sky=False
            s.prog['m'].write(mat(np.zeros(3) if key[0] else np.asarray(eye,float))); s.prog['cut'].value=1 if key[2] and not key[0] else 0; s.prog['fogm'].value=0.0 if key[0] else s.fog[2]; tex.use(0); va.render()
        if s.ms: 
            c.copy_framebuffer(s.fb,s.ms)
        a=np.frombuffer(s.fb.read(components=4,attachment=0),'u1').reshape(s.h,s.w,4)[::-1,:,:3]; z=np.frombuffer(s.fb.read(components=1,attachment=1,dtype='f4'),'f4').reshape(s.h,s.w)[::-1]
        return a.copy(),z.copy()
    def _cleardepth(s,t):
        t.depth_mask=True; s.ctx.scissor=None
        import ctypes
        s._cd=getattr(s,'_cd',None) or ctypes.CDLL('libGL.so.1' if __import__('ctypes.util',fromlist=['x']).find_library('GL') else 'libOpenGL.so.0').glClear
        s._cd(0x100)
def look(yaw,pitch=0):
    f=np.array([np.cos(yaw)*np.cos(pitch),np.sin(yaw)*np.cos(pitch),np.sin(pitch)]); r=np.array([np.sin(yaw),-np.cos(yaw),0]); d=np.cross(f,r); return np.stack([r,d,f])
