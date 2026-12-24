// The kernel's interface headers: only those third-party/system-interfaces.json
// lists (D-345). The unlisted ones are never compiled, so the fixture needs
// no header the build machine may lack; the rule reads the text.

#include <linux/gpio.h>

#if 0
#include <linux/kvm.h>  // expect: scada-system-interface
// clang-format off
#   include   <linux/netfilter/x_tables.h>  // expect: scada-system-interface
#include "linux/kvm.h"  // expect: scada-system-interface
#include <asm/byteorder.h>  // expect: scada-system-interface
#include <asm-generic/ioctl.h>  // expect: scada-system-interface
#include "asm/unistd.h"  // expect: scada-system-interface
// clang-format on
#endif

namespace fixture {

int lines() {
    return GPIO_V2_LINES_MAX;
}

}  // namespace fixture
