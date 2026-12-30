import subprocess,sys
import numpy as np
f=sys.argv[1]; x,y,w,h=380,40,420,70
p=subprocess.run(['ffmpeg','-v','error','-i',f,'-vf',f'crop={w}:{h}:{x}:{y},format=rgb24','-f','rawvideo','-'],capture_output=True).stdout
a=np.frombuffer(p,np.uint8).reshape(-1,h,w,3).astype(int)
# panel present: dark backdrop (mean luma low) and bright text pixels
luma=a.mean(axis=(1,2,3)); txt=((a[...,0]>200)&(a[...,1]>170)&(a[...,2]<150)).sum(axis=(1,2))
if not (len(a) and np.median(txt)>0): sys.exit(f'{f}: FAIL, no menu text found in most of the {len(a)} frames')
bad=(txt<0.5*np.median(txt)).sum()
print(f,'frames',len(a),'text px med',np.median(txt),'frames w/o menu text',bad,'luma min/med',luma.min().round(1),np.median(luma).round(1))
