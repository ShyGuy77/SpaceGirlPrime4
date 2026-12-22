// MP4-00C: neutral title hook placeholder. Do not inherit LA addresses or gameplay patches.
// The lifter may emit rt_hook calls for explicitly defined MP4 patches in a later phase.
#include "../cpu.h"

int rt_hook(Cpu *c, uint64_t site) {
    (void)c;
    (void)site;
    return 0;  // execute the translated original instruction
}
