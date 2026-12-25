/* Firmware pieces the runtime asks the port for: registered before its own, so these win. */
#include "lair.h"
extern "C" void ps3_load_prx_modules(void) { lair_input_hle(); }
