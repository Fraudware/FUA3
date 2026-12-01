"""Create captured MUA3 compute pipelines on the actual native Vulkan driver."""
import argparse, ctypes as c, json, struct
from pathlib import Path
ap=argparse.ArgumentParser();ap.add_argument('library',type=Path);ap.add_argument('shaders',type=Path);a=ap.parse_args()
lib=c.CDLL(str(a.library.resolve()))
P=c.c_void_p;U=c.c_uint32
class Binding(c.Structure):_fields_=[('set',U),('binding',U),('kind',U)]
lib.swr_vk_create.restype=P;lib.swr_vk_destroy.argtypes=[P]
lib.swr_vk_compute_program.argtypes=[P,c.POINTER(U),c.c_size_t,c.POINTER(Binding),U];lib.swr_vk_compute_program.restype=P
lib.swr_vk_program_destroy.argtypes=[P]
v=lib.swr_vk_create();assert v,'Native device creation failed'
kinds={'uniform_buffer':0,'storage_buffer':1,'combined_image_sampler':2,'storage_image':3};n=0
try:
 for s in json.loads((a.shaders/'manifest.json').read_text())['shaders']:
  if s['stage']!='comp':continue
  b=(a.shaders/s['spirv']).read_bytes();words=(U*(len(b)//4)).from_buffer_copy(b)
  binds=(Binding*len(s['bindings']))(*(Binding(x['set'],x['binding'],kinds[x['type']]) for x in s['bindings']))
  p=lib.swr_vk_compute_program(v,words,len(b),binds,len(binds));assert p,s['spirv']
  lib.swr_vk_program_destroy(p);n+=1;print('Native pipeline PASS',s['spirv'],flush=True)
finally:lib.swr_vk_destroy(v)
print(f'PASS: {n} captured compute shaders compiled into native Vulkan pipelines; not dispatched')
