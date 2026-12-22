"""Actual NVN pacer in fake time: native/QA cadence survives until opt-in headroom."""
import os,subprocess
from pathlib import Path
root=Path(__file__).resolve().parents[1]
s=(root/'runtime/nvn/objects.c').read_text(encoding='utf-8')
begin=s.index('static void present_pace(int interval)');end=s.index('\nNVN(nvnQueuePresentTexture)',begin)
prefix=r'''
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <assert.h>
#include <string.h>
#define ENV getenv
#define LOG(...) ((void)0)
static uint64_t now=1000000000ull,qa;
static int headroom;
uint64_t g_present_sleep_ns,g_blocked_ns;
int g_out_present_interval;
static uint64_t plat_now_ns(void){return now;}
static void plat_sleep_until_ns(uint64_t t){now=t;}
static uint64_t mp4_realtime_qa_period_ns(void){return qa;}
static int mp4_realtime_headroom_active(void){return headroom;}
'''
suffix=r'''
int main(int argc,char **argv){
 assert(argc==2);uint64_t period=16666667;int interval=1;
 _putenv_s("LARECOMP_PRESENT_INTERVAL","");
 if(!strcmp(argv[1],"qa45")){qa=22222222;period=qa;}
 else if(!strcmp(argv[1],"qa30")){qa=33333333;period=qa;}
 else if(!strcmp(argv[1],"slower")){qa=22222222;interval=2;period=33333334;}
 else if(!strcmp(argv[1],"forced2")){_putenv_s("LARECOMP_PRESENT_INTERVAL","2");period=33333334;}
 else assert(!strcmp(argv[1],"native"));
 present_pace(interval);assert(!g_present_sleep_ns);
 now+=1000000;present_pace(interval);
 assert(g_present_sleep_ns==period-1000000 && g_blocked_ns==g_present_sleep_ns);
 if(!qa){
  uint64_t before=g_present_sleep_ns;headroom=1;now+=1000000;present_pace(interval);
  assert(g_out_present_interval==0 && g_present_sleep_ns==before && g_blocked_ns==before);
 }
 return 0;
}
'''
p=root/'build/test_mp4_headroom_pacer.c';p.write_text(prefix+s[begin:end]+suffix,encoding='utf-8')
clang=Path(os.environ.get('MSYS2_ROOT','C:/msys64'))/'ucrt64/bin/clang.exe';exe=p.with_suffix('.exe')
subprocess.run([str(clang),'-O2','-Wall','-Wextra','-Werror',str(p),'-o',str(exe)],check=True)
for case in ('native','qa45','qa30','slower','forced2'):subprocess.run([str(exe),case],check=True)
print('PASS: actual NVN pacer native/QA/slower/forced cadence; opt-in headroom alone removes waits')
