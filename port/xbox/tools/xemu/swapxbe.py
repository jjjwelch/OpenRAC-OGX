import sys,os
iso,old,new=sys.argv[1:4]
o=open(old,'rb').read();n=open(new,'rb').read()
if len(n)>((len(o)+2047)//2048)*2048: sys.exit('new xbe larger than the slot: rebuild the iso')
f=open(iso,'r+b');head=o[:65536];step=2048;pos=0;found=-1
off_file=iso+'.xbe_offset'
if os.path.exists(off_file): found=int(open(off_file).read())
else:
    f.seek(0)
    while True:
        b=f.read(64<<20)
        if not b: break
        i=b.find(head)
        if i>=0: found=pos+i;break
        pos+=len(b)-65536; f.seek(pos)
    open(off_file,'w').write(str(found))
assert found>=0
f.seek(found);f.write(n+b'\0'*(((len(o)+2047)//2048)*2048-len(n)));f.close()
print('xbe at',found,'old',len(o),'new',len(n))
