"""Compile the ACTUAL new_chunk with mocked VMA calls. No runtime build, GPU or game."""
import os
import subprocess
from pathlib import Path

root = Path(__file__).resolve().parents[1]
source = (root/'runtime/nvn/vulkan/exec.c').read_text(encoding='utf-8')
body = source[source.index('#define CHUNK_SIZE (64ull << 20)'):source.index('// (planar reflections) while their draws')]
fixture = r'''
#include <vma/vk_mem_alloc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#define LOG(...) ((void)0)
static struct { VmaAllocator vma; } g_vk;
static bool g_vk_memory_trace;
static VkPhysicalDeviceMemoryProperties props;
static VmaBudget budget[VK_MAX_MEMORY_HEAPS];
static VkResult lookup = VK_SUCCESS;
static VmaMemoryUsage selected[8];
static unsigned creates;
static bool oom, fail_all;
VkResult vmaFindMemoryTypeIndexForBufferInfo(VmaAllocator a,const VkBufferCreateInfo *b,const VmaAllocationCreateInfo *c,uint32_t *t) {
 (void)a;(void)b;(void)c;*t=0;return lookup;
}
void vmaGetMemoryProperties(VmaAllocator a,const VkPhysicalDeviceMemoryProperties **p){(void)a;*p=&props;}
void vmaGetHeapBudgets(VmaAllocator a,VmaBudget *b){(void)a;memcpy(b,budget,sizeof budget);}
VkResult vmaCreateBuffer(VmaAllocator a,const VkBufferCreateInfo *b,const VmaAllocationCreateInfo *c,VkBuffer *v,VmaAllocation *m,VmaAllocationInfo *i){
 (void)a;(void)b;selected[creates++]=c->usage;
 if(fail_all || (oom && creates==1))return VK_ERROR_OUT_OF_DEVICE_MEMORY;
 *v=(VkBuffer)(uintptr_t)creates;*m=(VmaAllocation)(uintptr_t)creates;memset(i,0,sizeof *i);return VK_SUCCESS;
}
void vmaGetMemoryTypeProperties(VmaAllocator a,uint32_t t,VkMemoryPropertyFlags *f){(void)a;*f=props.memoryTypes[t].propertyFlags;}
static void vk_log_memory(const char *s){(void)s;}
static void vk_memory_trace_ring(const char *e,VmaAllocation m,uint64_t s,uint64_t l,uint64_t p){(void)e;(void)m;(void)s;(void)l;(void)p;}
/* ACTUAL_BODY */
int main(int argc,char **argv){
 assert(argc==2);const char *test=argv[1];
 g_vk.vma=(VmaAllocator)(uintptr_t)1;
 props.memoryTypes[0].propertyFlags=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
 budget[0].budget=24ull<<30;
 _putenv_s("MP4_STAGING_LIMIT_FIX", "1");_putenv_s("LARECOMP_VK_STAGING_MAX_MB","512");
 _putenv_s("LARECOMP_VK_RING_BAR","");_putenv_s("LARECOMP_VK_RING_SYSMEM","");
 ring_alloc_bytes=512ull<<20;
 VmaMemoryUsage expected=VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
 if(!strcmp(test,"legacy")){_putenv_s("MP4_STAGING_LIMIT_FIX","0");expected=VMA_MEMORY_USAGE_AUTO;}
 else if(!strcmp(test,"unset")){_putenv_s("MP4_STAGING_LIMIT_FIX","");} // release default honors limit
 else if(!strcmp(test,"invalid-toggle")){_putenv_s("MP4_STAGING_LIMIT_FIX","2");expected=VMA_MEMORY_USAGE_AUTO;}
 else if(!strcmp(test,"under")){ring_alloc_bytes=384ull<<20;expected=VMA_MEMORY_USAGE_AUTO;}
 else if(!strcmp(test,"boundary")){ring_alloc_bytes=448ull<<20;expected=VMA_MEMORY_USAGE_AUTO;}
 else if(!strcmp(test,"bar-pressure")){ring_alloc_bytes=0;budget[0].budget=64ull<<20;}
 else if(!strcmp(test,"legacy-bar-pressure")){_putenv_s("MP4_STAGING_LIMIT_FIX","0");ring_alloc_bytes=0;budget[0].budget=64ull<<20;}
 else if(!strcmp(test,"override-bar")){_putenv_s("LARECOMP_VK_RING_BAR","1");}
 else if(!strcmp(test,"lookup-failure")){lookup=VK_ERROR_FEATURE_NOT_PRESENT;}
 else if(!strcmp(test,"nonlocal-type")){props.memoryTypes[0].propertyFlags=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;}
 else if(!strcmp(test,"force-system")){ring_alloc_bytes=0;_putenv_s("LARECOMP_VK_RING_SYSMEM","1");}
 else if(!strcmp(test,"oom-retry")){ring_alloc_bytes=0;oom=true;}
 else if(!strcmp(test,"all-failed")){ring_alloc_bytes=0;fail_all=true;}
 else if(!strcmp(test,"default-budget")){_putenv_s("LARECOMP_VK_STAGING_MAX_MB","");expected=VMA_MEMORY_USAGE_AUTO;}
 else if(!strcmp(test,"invalid-budget")){_putenv_s("LARECOMP_VK_STAGING_MAX_MB","64");expected=VMA_MEMORY_USAGE_AUTO;}
 else assert(!strcmp(test,"over"));
 uint64_t before=ring_alloc_bytes;
 int index=new_chunk(64ull<<20);
 if(fail_all){assert(index==-1 && nchunks==0 && ring_alloc_bytes==before && creates==2);}
 else {
  assert(index==0 && nchunks==1 && ring_alloc_bytes==before+(64ull<<20));
  if(oom){assert(creates==2 && selected[0]==VMA_MEMORY_USAGE_AUTO && selected[1]==VMA_MEMORY_USAGE_AUTO_PREFER_HOST);
   assert(new_chunk(64ull<<20)==1 && selected[2]==VMA_MEMORY_USAGE_AUTO_PREFER_HOST);}
  else assert(creates==1 && selected[0]==expected);
 }
 free(chunks);return 0;
}
'''
output = root/'build/test_mp4_staging_policy.c'
output.write_text(fixture.replace('/* ACTUAL_BODY */', body),encoding='utf-8')
prefix = Path(os.environ.get('MSYS2_ROOT', 'C:/msys64'))/'ucrt64'
exe = output.with_suffix('.exe')
subprocess.run([str(prefix/'bin/clang.exe'),'-O2','-Wall','-Wextra','-Werror','-Wno-unused-variable','-Wno-unused-function','-I'+str(prefix/'include'),str(output),'-o',str(exe)],check=True)
tests=('legacy','unset','invalid-toggle','under','boundary','over','bar-pressure','legacy-bar-pressure','override-bar','lookup-failure','nonlocal-type','force-system','oom-retry','all-failed','default-budget','invalid-budget')
for case in tests: subprocess.run([str(exe),case],check=True,capture_output=True,text=True)
print(f'PASS: actual new_chunk policy, {len(tests)} cases; legacy/default/edge/BAR/forced-host/OOM-retry/failure paths; no GPU/game')
