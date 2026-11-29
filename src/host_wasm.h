#ifndef HOST_WASM_H
#define HOST_WASM_H

#ifdef ENABLE_HOST_WASM

#include "quickjs.h"

int js_init_host_wasm(JSContext *ctx);

#endif /* ENABLE_HOST_WASM */

#endif /* HOST_WASM_H */
