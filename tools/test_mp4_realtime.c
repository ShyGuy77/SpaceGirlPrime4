// Synthetic clock, guard and bit-pattern tests; no game, DLL or guest memory.
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "mp4_realtime.h"
int g_game_is_la;
static bool guards = true;
static uint64_t now = 1000000000ull;
static unsigned stores;
static uint32_t pair;
uint64_t plat_now_ns(void) { return now; }
bool mp4_realtime_test_word(uint64_t a, uint32_t w) { (void)a; (void)w; return guards; }
void mp4_realtime_test_pair(uint32_t w) { pair = w; stores++; }
static float value(uint32_t w) { float f; memcpy(&f,&w,4); return f; }
static void near(float a, float b) { assert(fabsf(a-b) < 0.000001f); }
int main(void) {
    Mp4RealtimeAverage s = {0};
    near(mp4_realtime_average(&s,now),1.f/60);
    for (int i=0;i<8;i++) near(mp4_realtime_average(&s,now+=33333333),1.f/30);
    for (int i=0;i<5;i++) mp4_realtime_average(&s,now+=16666667);
    near(mp4_realtime_average(&s,now+=16666667),1.f/60);
    near(mp4_realtime_average(&s,now+=300000000),1.f/60);
    near(mp4_realtime_average(&s,now+=100000000),1.f/15);
    near(mp4_realtime_average(&s,now),1.f/60);
    near(mp4_realtime_average(&s,now-=1),1.f/60);
    _putenv_s("MP4_QA_FPS","45");
    _putenv_s("MP4_REALTIME","0"); mp4_realtime_reset();
    assert(mp4_realtime_qa_period_ns()==0);
    assert(rt_mp4_realtime_step_bits(0x3d088889)==0x3d088889 && stores==0);
    assert(rt_mp4_realtime_tolerance_bits(123)==123);
    _putenv_s("MP4_REALTIME","1"); guards=false; mp4_realtime_reset();
    assert(mp4_realtime_qa_period_ns()==0);
    assert(rt_mp4_realtime_step_bits(123)==123 && stores==0);
    guards=true; mp4_realtime_reset();
    assert(mp4_realtime_qa_period_ns()==22222222);
    _putenv_s("MP4_QA_FPS","0"); mp4_realtime_reset();
    assert(mp4_realtime_qa_period_ns()==0);
    mp4_realtime_present();
    for(int i=0;i<8;i++) { now+=33333333; mp4_realtime_present(); }
    const uint32_t invalid[]={0,0x80000000,0xbf800000,0x7fc01234,0x7f800000};
    for(unsigned i=0;i<sizeof invalid/sizeof *invalid;i++) assert(rt_mp4_realtime_step_bits(invalid[i])==invalid[i]);
    assert(stores==0);
    near(value(rt_mp4_realtime_step_bits(0x3c888889)),1.f/30);
    near(value(pair),1.f/30); assert(stores==1);
    near(value(rt_mp4_realtime_tolerance_bits(0x3c888889)),1.f/60);
    now+=300000000; mp4_realtime_present();
    near(value(rt_mp4_realtime_step_bits(0x3c888889)),1.f/60);
    near(value(rt_mp4_realtime_tolerance_bits(0x3c888889)),1.f/120);
    _putenv_s("MP4_QA_FPS","30"); mp4_realtime_reset(); assert(mp4_realtime_qa_period_ns()==33333333);
    _putenv_s("MP4_QA_FPS","60"); mp4_realtime_reset(); assert(mp4_realtime_qa_period_ns()==16666667);
    _putenv_s("MP4_QA_FPS","invalid"); mp4_realtime_reset(); assert(mp4_realtime_qa_period_ns()==0);
    _putenv_s("MP4_QA_FPS","45"); _putenv_s("MP4_TIMING_PROBE","1");
    mp4_realtime_reset(); assert(mp4_realtime_qa_period_ns()==0);
    _putenv_s("MP4_TIMING_PROBE", "0"); _putenv_s("MP4_QA_FPS", "0");
    _putenv_s("MP4_HEADROOM_FROM_FRAME", "5835");
    mp4_realtime_reset();
    mp4_realtime_diagnostic_frame(5735); assert(!mp4_realtime_headroom_active());
    mp4_realtime_diagnostic_frame(5834); assert(!mp4_realtime_headroom_active());
    mp4_realtime_diagnostic_frame(5835); assert(mp4_realtime_headroom_active());
    mp4_realtime_diagnostic_frame(6000); assert(mp4_realtime_headroom_active());
    const char *invalid_from[] = {"0","5735","5834","-1","bad","5835x","18446744073709551616"};
    for (unsigned i=0;i<sizeof invalid_from/sizeof *invalid_from;i++) {
        _putenv_s("MP4_HEADROOM_FROM_FRAME",invalid_from[i]);mp4_realtime_reset();
        mp4_realtime_diagnostic_frame(9000);assert(!mp4_realtime_headroom_active());
    }
    _putenv_s("MP4_HEADROOM_FROM_FRAME","5835");
    _putenv_s("MP4_QA_FPS","45");mp4_realtime_reset();mp4_realtime_diagnostic_frame(6000);
    assert(!mp4_realtime_headroom_active() && mp4_realtime_qa_period_ns()==22222222);
    _putenv_s("MP4_QA_FPS","0");_putenv_s("MP4_TIMING_PROBE","1");
    mp4_realtime_reset();mp4_realtime_diagnostic_frame(6000);assert(!mp4_realtime_headroom_active());
    _putenv_s("MP4_TIMING_PROBE","0");guards=false;
    mp4_realtime_reset();mp4_realtime_diagnostic_frame(6000);assert(!mp4_realtime_headroom_active());
    guards=true;_putenv_s("MP4_REALTIME","0");
    mp4_realtime_reset();mp4_realtime_diagnostic_frame(6000);assert(!mp4_realtime_headroom_active());
    _putenv_s("MP4_REALTIME","1");_putenv_s("MP4_HEADROOM_FROM_FRAME","");
    mp4_realtime_reset();mp4_realtime_diagnostic_frame(9000);assert(!mp4_realtime_headroom_active());
    _putenv_s("MP4_REALTIME", ""); mp4_realtime_reset();
    assert(!mp4_realtime_headroom_active() && mp4_realtime_qa_period_ns()==0);
    near(value(rt_mp4_realtime_step_bits(0x3d088889)),1.f/60);
    guards=false;mp4_realtime_reset();assert(rt_mp4_realtime_step_bits(123)==123);
    guards=true;
    puts("PASS: averaging, cap/recovery, original bits, failed guards and coupled step/pair/tolerance");
    puts("PASS: post-replay headroom activation, original-route protection, reset/default/invalid/QA/probe/guard gates");
}
