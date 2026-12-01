"""Exercise native Vulkan resource descriptors and compute execution."""
import ctypes as c
from pathlib import Path
P=c.c_void_p;U=c.c_uint32;S=c.c_size_t
root=Path(__file__).resolve().parents[2]
lib=c.CDLL(str(root/'bin/native-vulkan.dll'))
class R(c.Structure):_fields_=[('set',U),('binding',U),('kind',U)]
class B(c.Structure):_fields_=[('set',U),('binding',U),('buffer',P),('offset',S),('bytes',S)]
lib.swr_vk_create.restype=P;lib.swr_vk_destroy.argtypes=[P]
lib.swr_vk_buffer_create.argtypes=[P,S];lib.swr_vk_buffer_create.restype=P
lib.swr_vk_buffer_mapped.argtypes=[P];lib.swr_vk_buffer_mapped.restype=P
lib.swr_vk_buffer_destroy.argtypes=[P]
lib.swr_vk_compute_program.argtypes=[P,c.POINTER(U),S,c.POINTER(R),U];lib.swr_vk_compute_program.restype=P
lib.swr_vk_program_destroy.argtypes=[P]
lib.swr_vk_begin.argtypes=[P,U];lib.swr_vk_submit.argtypes=[P,U]
lib.swr_vk_wait.argtypes=[P,U,P,S]
lib.swr_vk_dispatch.argtypes=[P,U,P,c.POINTER(B),U,U,U,U]
v=lib.swr_vk_create();assert v
code=(root/'bin/native-check-comp.spv').read_bytes();words=(U*(len(code)//4)).from_buffer_copy(code)
p=lib.swr_vk_compute_program(v,words,len(code),(R*2)(R(2,0,0),R(2,32,1)),2);assert p
buffers=[]
try:
 for slot in range(2):
  inp=lib.swr_vk_buffer_create(v,16);out=lib.swr_vk_buffer_create(v,65536);assert inp and out
  buffers.append((inp,out))
 for batch in range(64):
  for slot,(inp,out) in enumerate(buffers):
   assert lib.swr_vk_begin(v,slot)
   (U*4).from_address(lib.swr_vk_buffer_mapped(inp))[0]=batch*2+slot
   binds=(B*2)(B(2,0,inp,0,16),B(2,32,out,0,65536))
   assert lib.swr_vk_dispatch(v,slot,p,binds,2,256,1,1)
   assert lib.swr_vk_submit(v,slot)
  for slot,(_,out) in enumerate(buffers):
   assert lib.swr_vk_wait(v,slot,None,0)
   data=(U*16384).from_address(lib.swr_vk_buffer_mapped(out))
   assert all(x==((batch*2+slot+i*2654435761)&0xffffffff) for i,x in enumerate(data)),(batch,slot)
 print('PASS: 128 native compute dispatches; 2097152 outputs correct; persistent buffers, per-frame descriptor reuse, no GLES/ANGLE')
finally:
 for i,(inp,out) in enumerate(buffers):
  lib.swr_vk_wait(v,i,None,0);lib.swr_vk_buffer_destroy(inp);lib.swr_vk_buffer_destroy(out)
 lib.swr_vk_program_destroy(p);lib.swr_vk_destroy(v)
