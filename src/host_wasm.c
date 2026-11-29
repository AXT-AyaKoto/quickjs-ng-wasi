#ifdef ENABLE_HOST_WASM

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "host_wasm.h"

/* -------------------------------------------------------------------------
 * Host bridge ABI (import module: "host_wasm")
 * ------------------------------------------------------------------------- */

#define HOST_WASM_VAL_UNDEFINED 0u
#define HOST_WASM_VAL_F64       1u
#define HOST_WASM_VAL_I64       2u

#define HOST_WASM_ERR_COMPILE   (-1)
#define HOST_WASM_ERR_LINK      (-2)
#define HOST_WASM_ERR_RUNTIME   (-3)
#define HOST_WASM_ERR_TYPE      (-4)
#define HOST_WASM_ERR_RANGE     (-5)
#define HOST_WASM_ERR_GENERIC   (-6)

typedef struct {
    uint32_t tag;      /* 0 = undefined, 1 = number (f64), 2 = bigint (i64) */
    uint32_t reserved; /* 0 */
    union {
        double  f64;   /* tag == 1 */
        int64_t i64;   /* tag == 2 (two's complement) */
    } u;
} HostWasmVal;

_Static_assert(sizeof(HostWasmVal) == 16, "HostWasmVal must be 16 bytes");
_Static_assert(offsetof(HostWasmVal, tag) == 0, "HostWasmVal.tag offset");
_Static_assert(offsetof(HostWasmVal, reserved) == 4, "HostWasmVal.reserved offset");
_Static_assert(offsetof(HostWasmVal, u) == 8, "HostWasmVal.u offset");

#define HOST_WASM_IMPORT(name) \
    __attribute__((import_module("host_wasm"), import_name(name)))

HOST_WASM_IMPORT("validate")
extern int32_t host_wasm_validate(const uint8_t *bytes_ptr, uint32_t bytes_len);

HOST_WASM_IMPORT("module_new")
extern int32_t host_wasm_module_new(const uint8_t *bytes_ptr, uint32_t bytes_len);

HOST_WASM_IMPORT("module_exports_json")
extern int32_t host_wasm_module_exports_json(int32_t mod_handle,
                                             uint8_t *out_ptr, uint32_t out_cap);

HOST_WASM_IMPORT("module_imports_json")
extern int32_t host_wasm_module_imports_json(int32_t mod_handle,
                                             uint8_t *out_ptr, uint32_t out_cap);

HOST_WASM_IMPORT("instance_new")
extern int32_t host_wasm_instance_new(int32_t mod_handle);

HOST_WASM_IMPORT("instance_call")
extern int32_t host_wasm_instance_call(int32_t inst_handle, uint32_t export_idx,
                                       const HostWasmVal *args_ptr, uint32_t argc,
                                       HostWasmVal *ret_ptr, uint32_t ret_cap);

HOST_WASM_IMPORT("handle_drop")
extern void host_wasm_handle_drop(int32_t handle);

HOST_WASM_IMPORT("last_error_len")
extern int32_t host_wasm_last_error_len(void);

HOST_WASM_IMPORT("last_error_read")
extern int32_t host_wasm_last_error_read(uint8_t *out_ptr, uint32_t out_cap);

/* -------------------------------------------------------------------------
 * QuickJS class IDs & opaque data
 * ------------------------------------------------------------------------- */

enum {
    WASM_ERR_COMPILE = 0,
    WASM_ERR_LINK    = 1,
    WASM_ERR_RUNTIME = 2,
};

static JSClassID js_wasm_module_class_id;
static JSClassID js_wasm_instance_class_id;
static JSClassID js_wasm_compile_error_class_id;
static JSClassID js_wasm_link_error_class_id;
static JSClassID js_wasm_runtime_error_class_id;

typedef struct {
    int32_t handle;
} WasmModuleData;

typedef struct {
    int32_t handle;
    JSValue exports_obj;
} WasmInstanceData;

static void wasm_module_finalizer(JSRuntime *rt, JSValueConst val)
{
    WasmModuleData *data = JS_GetOpaque(val, js_wasm_module_class_id);
    if (data) {
        if (data->handle > 0)
            host_wasm_handle_drop(data->handle);
        js_free_rt(rt, data);
    }
}

static void wasm_instance_finalizer(JSRuntime *rt, JSValueConst val)
{
    WasmInstanceData *data = JS_GetOpaque(val, js_wasm_instance_class_id);
    if (data) {
        JS_FreeValueRT(rt, data->exports_obj);
        if (data->handle > 0)
            host_wasm_handle_drop(data->handle);
        js_free_rt(rt, data);
    }
}

static void wasm_instance_gc_mark(JSRuntime *rt, JSValueConst val,
                                  JS_MarkFunc *mark_func)
{
    WasmInstanceData *data = JS_GetOpaque(val, js_wasm_instance_class_id);
    if (data)
        JS_MarkValue(rt, data->exports_obj, mark_func);
}

static const JSClassDef js_wasm_module_class = {
    "WebAssembly.Module",
    .finalizer = wasm_module_finalizer,
};

static const JSClassDef js_wasm_instance_class = {
    "WebAssembly.Instance",
    .finalizer = wasm_instance_finalizer,
    .gc_mark = wasm_instance_gc_mark,
};

static const JSClassDef js_wasm_compile_error_class = {
    "WebAssembly.CompileError",
    .finalizer = NULL,
};

static const JSClassDef js_wasm_link_error_class = {
    "WebAssembly.LinkError",
    .finalizer = NULL,
};

static const JSClassDef js_wasm_runtime_error_class = {
    "WebAssembly.RuntimeError",
    .finalizer = NULL,
};

static int register_class_once(JSRuntime *rt, JSClassID *pclass_id,
                               const JSClassDef *def)
{
    if (*pclass_id == 0)
        JS_NewClassID(rt, pclass_id);
    if (!JS_IsRegisteredClass(rt, *pclass_id))
        return JS_NewClass(rt, *pclass_id, def);
    return 0;
}

/* -------------------------------------------------------------------------
 * Error helpers
 * ------------------------------------------------------------------------- */

static JSClassID wasm_error_class_id_for_magic(int magic)
{
    switch (magic) {
    case WASM_ERR_COMPILE:
        return js_wasm_compile_error_class_id;
    case WASM_ERR_LINK:
        return js_wasm_link_error_class_id;
    case WASM_ERR_RUNTIME:
    default:
        return js_wasm_runtime_error_class_id;
    }
}

static JSValue wasm_error_make(JSContext *ctx, JSValueConst proto,
                               JSValueConst msg_val, JSValueConst opts_val)
{
    JSValue err;

    err = JS_NewError(ctx);
    if (JS_IsException(err))
        return err;
    if (JS_SetPrototype(ctx, err, proto) < 0) {
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    if (!JS_IsUndefined(msg_val)) {
        JSValue msg = JS_ToString(ctx, msg_val);
        if (JS_IsException(msg)) {
            JS_FreeValue(ctx, err);
            return JS_EXCEPTION;
        }
        if (JS_DefinePropertyValueStr(ctx, err, "message", msg,
                                      JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
            JS_FreeValue(ctx, err);
            return JS_EXCEPTION;
        }
    }
    if (JS_IsObject(opts_val)) {
        JSAtom cause_atom = JS_NewAtom(ctx, "cause");
        int has_cause;
        if (cause_atom == JS_ATOM_NULL) {
            JS_FreeValue(ctx, err);
            return JS_EXCEPTION;
        }
        has_cause = JS_HasProperty(ctx, opts_val, cause_atom);
        if (has_cause < 0) {
            JS_FreeAtom(ctx, cause_atom);
            JS_FreeValue(ctx, err);
            return JS_EXCEPTION;
        }
        if (has_cause) {
            JSValue cause = JS_GetProperty(ctx, opts_val, cause_atom);
            JS_FreeAtom(ctx, cause_atom);
            if (JS_IsException(cause)) {
                JS_FreeValue(ctx, err);
                return JS_EXCEPTION;
            }
            if (JS_DefinePropertyValueStr(ctx, err, "cause", cause,
                                          JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
                JS_FreeValue(ctx, err);
                return JS_EXCEPTION;
            }
        } else {
            JS_FreeAtom(ctx, cause_atom);
        }
    }
    return err;
}

static JSValue wasm_error_constructor(JSContext *ctx, JSValueConst new_target,
                                      int argc, JSValueConst *argv, int magic)
{
    JSValue proto = JS_UNDEFINED;
    JSValue err;
    JSClassID class_id = wasm_error_class_id_for_magic(magic);

    if (JS_IsObject(new_target)) {
        proto = JS_GetPropertyStr(ctx, new_target, "prototype");
        if (JS_IsException(proto))
            return JS_EXCEPTION;
        if (!JS_IsObject(proto)) {
            JS_FreeValue(ctx, proto);
            proto = JS_GetClassProto(ctx, class_id);
        }
    } else {
        proto = JS_GetClassProto(ctx, class_id);
    }

    err = wasm_error_make(ctx, proto,
                          argc >= 1 ? argv[0] : JS_UNDEFINED,
                          argc >= 2 ? argv[1] : JS_UNDEFINED);
    JS_FreeValue(ctx, proto);
    return err;
}

static JSValue throw_host_wasm_error(JSContext *ctx, int32_t err_code)
{
    char stack_buf[512];
    char *buf = stack_buf;
    int32_t msg_len = host_wasm_last_error_len();
    int32_t nread = 0;
    JSValue res;

    if (msg_len > 0) {
        if ((size_t)msg_len >= sizeof(stack_buf)) {
            buf = js_malloc(ctx, (size_t)msg_len + 1);
            if (!buf)
                return JS_EXCEPTION;
        }
        nread = host_wasm_last_error_read((uint8_t *)buf, (uint32_t)msg_len);
        if (nread < 0)
            nread = 0;
        else if (nread > msg_len)
            nread = msg_len;
    }
    buf[nread] = '\0';

    switch (err_code) {
    case HOST_WASM_ERR_COMPILE:
    case HOST_WASM_ERR_LINK:
    case HOST_WASM_ERR_RUNTIME:
        {
            JSClassID cid;
            JSValue proto, msg, err;
            if (err_code == HOST_WASM_ERR_COMPILE)
                cid = js_wasm_compile_error_class_id;
            else if (err_code == HOST_WASM_ERR_LINK)
                cid = js_wasm_link_error_class_id;
            else
                cid = js_wasm_runtime_error_class_id;

            proto = JS_GetClassProto(ctx, cid);
            msg = nread > 0 ? JS_NewStringLen(ctx, buf, (size_t)nread) : JS_UNDEFINED;
            if (JS_IsException(msg)) {
                JS_FreeValue(ctx, proto);
                res = JS_EXCEPTION;
                break;
            }
            err = wasm_error_make(ctx, proto, msg, JS_UNDEFINED);
            JS_FreeValue(ctx, msg);
            JS_FreeValue(ctx, proto);
            if (JS_IsException(err)) {
                res = JS_EXCEPTION;
                break;
            }
            res = JS_Throw(ctx, err);
            break;
        }
    case HOST_WASM_ERR_TYPE:
        res = JS_ThrowTypeError(ctx, "%s", nread > 0 ? buf : "WebAssembly TypeError");
        break;
    case HOST_WASM_ERR_RANGE:
        res = JS_ThrowRangeError(ctx, "%s", nread > 0 ? buf : "WebAssembly RangeError");
        break;
    case HOST_WASM_ERR_GENERIC:
    default:
        res = JS_ThrowPlainError(ctx, "%s", nread > 0 ? buf : "WebAssembly host error");
        break;
    }

    if (buf != stack_buf)
        js_free(ctx, buf);
    return res;
}

/* -------------------------------------------------------------------------
 * BufferSource extraction (ArrayBuffer / TypedArray / DataView)
 * ------------------------------------------------------------------------- */

static int get_buffer_source(JSContext *ctx, JSValueConst val,
                             const uint8_t **pptr, uint32_t *plen,
                             JSValue *phold)
{
    JSValue ab = JS_UNDEFINED;
    uint8_t *ab_data;
    size_t ab_size = 0;
    size_t byte_offset = 0;
    size_t byte_length = 0;

    *pptr = NULL;
    *plen = 0;
    *phold = JS_UNDEFINED;

    if (JS_GetTypedArrayType(val) >= 0) {
        ab = JS_GetTypedArrayBuffer(ctx, val, &byte_offset, &byte_length, NULL);
        if (JS_IsException(ab))
            return -1;
        ab_data = JS_GetArrayBuffer(ctx, &ab_size, ab);
        if (!ab_data) {
            JS_FreeValue(ctx, ab);
            return -1;
        }
    } else if (JS_IsDataView(val)) {
        JSValue off_val, len_val;
        uint64_t off64 = 0, len64 = 0;

        ab = JS_GetPropertyStr(ctx, val, "buffer");
        if (JS_IsException(ab))
            return -1;

        off_val = JS_GetPropertyStr(ctx, val, "byteOffset");
        if (JS_IsException(off_val)) {
            JS_FreeValue(ctx, ab);
            return -1;
        }
        if (JS_ToIndex(ctx, &off64, off_val) < 0) {
            JS_FreeValue(ctx, off_val);
            JS_FreeValue(ctx, ab);
            return -1;
        }
        JS_FreeValue(ctx, off_val);

        len_val = JS_GetPropertyStr(ctx, val, "byteLength");
        if (JS_IsException(len_val)) {
            JS_FreeValue(ctx, ab);
            return -1;
        }
        if (JS_ToIndex(ctx, &len64, len_val) < 0) {
            JS_FreeValue(ctx, len_val);
            JS_FreeValue(ctx, ab);
            return -1;
        }
        JS_FreeValue(ctx, len_val);

        ab_data = JS_GetArrayBuffer(ctx, &ab_size, ab);
        if (!ab_data) {
            JS_FreeValue(ctx, ab);
            return -1;
        }
        byte_offset = (size_t)off64;
        byte_length = (size_t)len64;
    } else if (JS_IsArrayBuffer(val)) {
        ab_data = JS_GetArrayBuffer(ctx, &ab_size, val);
        if (!ab_data)
            return -1;
        byte_offset = 0;
        byte_length = ab_size;
    } else {
        JS_ThrowTypeError(ctx, "Argument must be a BufferSource");
        return -1;
    }

    if (byte_offset > ab_size || byte_length > ab_size - byte_offset) {
        JS_FreeValue(ctx, ab);
        JS_ThrowRangeError(ctx, "Buffer view is out of bounds");
        return -1;
    }
    if (byte_length > UINT32_MAX) {
        JS_FreeValue(ctx, ab);
        JS_ThrowRangeError(ctx, "BufferSource exceeds 4 GiB");
        return -1;
    }

    *pptr = ab_data + byte_offset;
    *plen = (uint32_t)byte_length;
    *phold = ab;
    return 0;
}

/* -------------------------------------------------------------------------
 * JSON metadata helper (module_exports_json / module_imports_json)
 * ------------------------------------------------------------------------- */

typedef int32_t (*HostWasmJsonFn)(int32_t mod_handle,
                                  uint8_t *out_ptr, uint32_t out_cap);

static JSValue fetch_host_json(JSContext *ctx, HostWasmJsonFn fn,
                               int32_t mod_handle)
{
    uint8_t stack_buf[1024];
    uint32_t stack_cap = (uint32_t)(sizeof(stack_buf) - 1);
    int32_t needed;
    JSValue parsed;

    needed = fn(mod_handle, stack_buf, stack_cap);
    if (needed < 0)
        return throw_host_wasm_error(ctx, needed);

    if ((uint32_t)needed <= stack_cap) {
        stack_buf[needed] = '\0';
        return JS_ParseJSON(ctx, (const char *)stack_buf, (size_t)needed,
                            "<host_wasm>");
    }

    uint8_t *heap_buf = js_malloc(ctx, (size_t)needed + 1);
    if (!heap_buf)
        return JS_EXCEPTION;

    int32_t n2 = fn(mod_handle, heap_buf, (uint32_t)needed);
    if (n2 < 0) {
        js_free(ctx, heap_buf);
        return throw_host_wasm_error(ctx, n2);
    }
    if (n2 > needed) {
        js_free(ctx, heap_buf);
        return JS_ThrowPlainError(ctx, "host_wasm JSON length changed unexpectedly");
    }
    heap_buf[n2] = '\0';
    parsed = JS_ParseJSON(ctx, (const char *)heap_buf, (size_t)n2, "<host_wasm>");
    js_free(ctx, heap_buf);
    return parsed;
}

/* -------------------------------------------------------------------------
 * WebAssembly.validate & WebAssembly.Module
 * ------------------------------------------------------------------------- */

static JSValue js_wasm_validate(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv)
{
    const uint8_t *ptr;
    uint32_t len;
    JSValue hold;
    int32_t ok;

    if (argc < 1)
        return JS_ThrowTypeError(ctx, "WebAssembly.validate requires 1 argument");
    if (get_buffer_source(ctx, argv[0], &ptr, &len, &hold) < 0)
        return JS_EXCEPTION;

    ok = host_wasm_validate(ptr, len);
    JS_FreeValue(ctx, hold);
    if (ok < 0)
        return throw_host_wasm_error(ctx, ok);
    return JS_NewBool(ctx, ok != 0);
}

static JSValue wasm_module_create(JSContext *ctx, JSValueConst new_target,
                                  JSValueConst bytes_val)
{
    const uint8_t *ptr;
    uint32_t len;
    JSValue hold, proto, obj;
    WasmModuleData *data;
    int32_t handle;

    if (get_buffer_source(ctx, bytes_val, &ptr, &len, &hold) < 0)
        return JS_EXCEPTION;

    handle = host_wasm_module_new(ptr, len);
    JS_FreeValue(ctx, hold);
    if (handle < 0)
        return throw_host_wasm_error(ctx, handle);

    if (JS_IsObject(new_target)) {
        proto = JS_GetPropertyStr(ctx, new_target, "prototype");
        if (JS_IsException(proto)) {
            host_wasm_handle_drop(handle);
            return JS_EXCEPTION;
        }
        if (!JS_IsObject(proto)) {
            JS_FreeValue(ctx, proto);
            proto = JS_GetClassProto(ctx, js_wasm_module_class_id);
        }
    } else {
        proto = JS_GetClassProto(ctx, js_wasm_module_class_id);
    }

    obj = JS_NewObjectProtoClass(ctx, proto, js_wasm_module_class_id);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) {
        host_wasm_handle_drop(handle);
        return JS_EXCEPTION;
    }

    data = js_malloc(ctx, sizeof(*data));
    if (!data) {
        host_wasm_handle_drop(handle);
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    data->handle = handle;
    JS_SetOpaque(obj, data);
    return obj;
}

static JSValue js_wasm_module_ctor(JSContext *ctx, JSValueConst new_target,
                                   int argc, JSValueConst *argv)
{
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "WebAssembly.Module requires 1 argument");
    return wasm_module_create(ctx, new_target, argv[0]);
}

static JSValue js_wasm_module_exports(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv)
{
    WasmModuleData *data;

    if (argc < 1)
        return JS_ThrowTypeError(ctx, "WebAssembly.Module.exports requires 1 argument");
    data = JS_GetOpaque2(ctx, argv[0], js_wasm_module_class_id);
    if (!data)
        return JS_EXCEPTION;
    return fetch_host_json(ctx, host_wasm_module_exports_json, data->handle);
}

static JSValue js_wasm_module_imports(JSContext *ctx, JSValueConst this_val,
                                      int argc, JSValueConst *argv)
{
    WasmModuleData *data;

    if (argc < 1)
        return JS_ThrowTypeError(ctx, "WebAssembly.Module.imports requires 1 argument");
    data = JS_GetOpaque2(ctx, argv[0], js_wasm_module_class_id);
    if (!data)
        return JS_EXCEPTION;
    return fetch_host_json(ctx, host_wasm_module_imports_json, data->handle);
}

/* -------------------------------------------------------------------------
 * Exported function wrapper & WebAssembly.Instance
 * ------------------------------------------------------------------------- */

#define HOST_WASM_STACK_VALS 16

static JSValue host_wasm_val_to_js(JSContext *ctx, const HostWasmVal *v)
{
    switch (v->tag) {
    case HOST_WASM_VAL_UNDEFINED:
        return JS_UNDEFINED;
    case HOST_WASM_VAL_F64:
        return JS_NewFloat64(ctx, v->u.f64);
    case HOST_WASM_VAL_I64:
        return JS_NewBigInt64(ctx, v->u.i64);
    default:
        return JS_ThrowPlainError(ctx, "Invalid host_wasm return tag: %u", v->tag);
    }
}

static JSValue wasm_export_func_call(JSContext *ctx, JSValueConst this_val,
                                     int argc, JSValueConst *argv,
                                     int magic, JSValueConst *func_data)
{
    WasmInstanceData *inst;
    uint32_t export_idx = 0;
    HostWasmVal stack_args[HOST_WASM_STACK_VALS];
    HostWasmVal stack_rets[HOST_WASM_STACK_VALS];
    HostWasmVal *args = stack_args;
    int32_t nret;
    int i;

    inst = JS_GetOpaque2(ctx, func_data[0], js_wasm_instance_class_id);
    if (!inst)
        return JS_EXCEPTION;
    if (JS_ToUint32(ctx, &export_idx, func_data[1]) < 0)
        return JS_EXCEPTION;

    if (argc > HOST_WASM_STACK_VALS) {
        args = js_malloc(ctx, (size_t)argc * sizeof(HostWasmVal));
        if (!args)
            return JS_EXCEPTION;
    }

    for (i = 0; i < argc; i++) {
        args[i].reserved = 0;
        if (JS_IsBigInt(argv[i])) {
            args[i].tag = HOST_WASM_VAL_I64;
            if (JS_ToBigInt64(ctx, &args[i].u.i64, argv[i]) < 0) {
                if (args != stack_args)
                    js_free(ctx, args);
                return JS_EXCEPTION;
            }
        } else if (JS_IsUndefined(argv[i])) {
            args[i].tag = HOST_WASM_VAL_UNDEFINED;
            args[i].u.i64 = 0;
        } else {
            args[i].tag = HOST_WASM_VAL_F64;
            if (JS_ToFloat64(ctx, &args[i].u.f64, argv[i]) < 0) {
                if (args != stack_args)
                    js_free(ctx, args);
                return JS_EXCEPTION;
            }
        }
    }

    nret = host_wasm_instance_call(inst->handle, export_idx,
                                   args, (uint32_t)argc,
                                   stack_rets, HOST_WASM_STACK_VALS);
    if (args != stack_args)
        js_free(ctx, args);

    if (nret < 0)
        return throw_host_wasm_error(ctx, nret);
    if (nret == 0)
        return JS_UNDEFINED;
    if (nret == 1)
        return host_wasm_val_to_js(ctx, &stack_rets[0]);

    if (nret > HOST_WASM_STACK_VALS)
        return JS_ThrowRangeError(ctx, "Too many return values from WebAssembly function");

    JSValue arr = JS_NewArray(ctx);
    if (JS_IsException(arr))
        return JS_EXCEPTION;
    for (i = 0; i < nret; i++) {
        JSValue elem = host_wasm_val_to_js(ctx, &stack_rets[i]);
        if (JS_IsException(elem)) {
            JS_FreeValue(ctx, arr);
            return JS_EXCEPTION;
        }
        if (JS_DefinePropertyValueUint32(ctx, arr, (uint32_t)i, elem,
                                         JS_PROP_C_W_E) < 0) {
            JS_FreeValue(ctx, arr);
            return JS_EXCEPTION;
        }
    }
    return arr;
}

static int validate_import_object(JSContext *ctx, JSValueConst import_obj)
{
    JSPropertyEnum *tab = NULL;
    uint32_t len = 0;

    if (JS_IsUndefined(import_obj))
        return 0;
    if (!JS_IsObject(import_obj)) {
        JS_ThrowTypeError(ctx, "WebAssembly importObject must be an object");
        return -1;
    }
    if (JS_GetOwnPropertyNames(ctx, &tab, &len, import_obj,
                               JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK | JS_GPN_ENUM_ONLY) < 0)
        return -1;
    JS_FreePropertyEnum(ctx, tab, len);
    if (len > 0) {
        JS_ThrowTypeError(ctx,
                          "WebAssembly importObject is not supported in this runtime");
        return -1;
    }
    return 0;
}

static JSValue wasm_instance_create(JSContext *ctx, JSValueConst new_target,
                                    JSValueConst mod_val, JSValueConst import_obj)
{
    WasmModuleData *mod_data;
    WasmInstanceData *inst_data;
    JSValue proto, inst_obj, exports_meta, exports_obj;
    int32_t inst_handle;
    int64_t arr_len = 0;

    mod_data = JS_GetOpaque2(ctx, mod_val, js_wasm_module_class_id);
    if (!mod_data)
        return JS_EXCEPTION;

    if (validate_import_object(ctx, import_obj) < 0)
        return JS_EXCEPTION;

    inst_handle = host_wasm_instance_new(mod_data->handle);
    if (inst_handle < 0)
        return throw_host_wasm_error(ctx, inst_handle);

    if (JS_IsObject(new_target)) {
        proto = JS_GetPropertyStr(ctx, new_target, "prototype");
        if (JS_IsException(proto)) {
            host_wasm_handle_drop(inst_handle);
            return JS_EXCEPTION;
        }
        if (!JS_IsObject(proto)) {
            JS_FreeValue(ctx, proto);
            proto = JS_GetClassProto(ctx, js_wasm_instance_class_id);
        }
    } else {
        proto = JS_GetClassProto(ctx, js_wasm_instance_class_id);
    }

    inst_obj = JS_NewObjectProtoClass(ctx, proto, js_wasm_instance_class_id);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(inst_obj)) {
        host_wasm_handle_drop(inst_handle);
        return JS_EXCEPTION;
    }

    inst_data = js_malloc(ctx, sizeof(*inst_data));
    if (!inst_data) {
        host_wasm_handle_drop(inst_handle);
        JS_FreeValue(ctx, inst_obj);
        return JS_EXCEPTION;
    }
    inst_data->handle = inst_handle;
    inst_data->exports_obj = JS_UNDEFINED;
    JS_SetOpaque(inst_obj, inst_data);

    exports_meta = fetch_host_json(ctx, host_wasm_module_exports_json, mod_data->handle);
    if (JS_IsException(exports_meta)) {
        JS_FreeValue(ctx, inst_obj);
        return JS_EXCEPTION;
    }

    if (JS_GetLength(ctx, exports_meta, &arr_len) < 0) {
        JS_FreeValue(ctx, exports_meta);
        JS_FreeValue(ctx, inst_obj);
        return JS_EXCEPTION;
    }

    exports_obj = JS_NewObject(ctx);
    if (JS_IsException(exports_obj)) {
        JS_FreeValue(ctx, exports_meta);
        JS_FreeValue(ctx, inst_obj);
        return JS_EXCEPTION;
    }

    for (int64_t i = 0; i < arr_len; i++) {
        JSValue entry = JS_GetPropertyUint32(ctx, exports_meta, (uint32_t)i);
        JSValue kind_val;
        const char *kind_str;
        bool is_func;

        if (JS_IsException(entry)) {
            JS_FreeValue(ctx, exports_obj);
            JS_FreeValue(ctx, exports_meta);
            JS_FreeValue(ctx, inst_obj);
            return JS_EXCEPTION;
        }
        kind_val = JS_GetPropertyStr(ctx, entry, "kind");
        if (JS_IsException(kind_val)) {
            JS_FreeValue(ctx, entry);
            JS_FreeValue(ctx, exports_obj);
            JS_FreeValue(ctx, exports_meta);
            JS_FreeValue(ctx, inst_obj);
            return JS_EXCEPTION;
        }
        kind_str = JS_ToCString(ctx, kind_val);
        JS_FreeValue(ctx, kind_val);
        if (!kind_str) {
            JS_FreeValue(ctx, entry);
            JS_FreeValue(ctx, exports_obj);
            JS_FreeValue(ctx, exports_meta);
            JS_FreeValue(ctx, inst_obj);
            return JS_EXCEPTION;
        }
        is_func = (strcmp(kind_str, "function") == 0);
        JS_FreeCString(ctx, kind_str);

        if (is_func) {
            JSValue name_val = JS_GetPropertyStr(ctx, entry, "name");
            const char *name_cstr;
            JSValue idx_val, fn;
            JSAtom prop_atom;

            if (JS_IsException(name_val)) {
                JS_FreeValue(ctx, entry);
                JS_FreeValue(ctx, exports_obj);
                JS_FreeValue(ctx, exports_meta);
                JS_FreeValue(ctx, inst_obj);
                return JS_EXCEPTION;
            }
            name_cstr = JS_ToCString(ctx, name_val);
            if (!name_cstr) {
                JS_FreeValue(ctx, name_val);
                JS_FreeValue(ctx, entry);
                JS_FreeValue(ctx, exports_obj);
                JS_FreeValue(ctx, exports_meta);
                JS_FreeValue(ctx, inst_obj);
                return JS_EXCEPTION;
            }
            idx_val = JS_NewUint32(ctx, (uint32_t)i);
            /* Strong reference to inst_obj keeps the Instance alive even if
               callers destructure instance.exports without retaining instance. */
            JSValueConst fn_data[2] = { inst_obj, idx_val };
            fn = JS_NewCFunctionData2(ctx, wasm_export_func_call, name_cstr,
                                      0, 0, 2, fn_data);
            JS_FreeCString(ctx, name_cstr);
            JS_FreeValue(ctx, idx_val);
            if (JS_IsException(fn)) {
                JS_FreeValue(ctx, name_val);
                JS_FreeValue(ctx, entry);
                JS_FreeValue(ctx, exports_obj);
                JS_FreeValue(ctx, exports_meta);
                JS_FreeValue(ctx, inst_obj);
                return JS_EXCEPTION;
            }
            prop_atom = JS_ValueToAtom(ctx, name_val);
            JS_FreeValue(ctx, name_val);
            if (prop_atom == JS_ATOM_NULL) {
                JS_FreeValue(ctx, fn);
                JS_FreeValue(ctx, entry);
                JS_FreeValue(ctx, exports_obj);
                JS_FreeValue(ctx, exports_meta);
                JS_FreeValue(ctx, inst_obj);
                return JS_EXCEPTION;
            }
            if (JS_DefinePropertyValue(ctx, exports_obj, prop_atom, fn,
                                       JS_PROP_ENUMERABLE) < 0) {
                JS_FreeAtom(ctx, prop_atom);
                JS_FreeValue(ctx, entry);
                JS_FreeValue(ctx, exports_obj);
                JS_FreeValue(ctx, exports_meta);
                JS_FreeValue(ctx, inst_obj);
                return JS_EXCEPTION;
            }
            JS_FreeAtom(ctx, prop_atom);
        }
        JS_FreeValue(ctx, entry);
    }
    JS_FreeValue(ctx, exports_meta);

    if (JS_FreezeObject(ctx, exports_obj) < 0) {
        JS_FreeValue(ctx, exports_obj);
        JS_FreeValue(ctx, inst_obj);
        return JS_EXCEPTION;
    }

    inst_data->exports_obj = exports_obj;
    return inst_obj;
}

static JSValue js_wasm_instance_ctor(JSContext *ctx, JSValueConst new_target,
                                     int argc, JSValueConst *argv)
{
    if (argc < 1)
        return JS_ThrowTypeError(ctx, "WebAssembly.Instance requires at least 1 argument");
    return wasm_instance_create(ctx, new_target, argv[0],
                                argc >= 2 ? argv[1] : JS_UNDEFINED);
}

static JSValue js_wasm_instance_get_exports(JSContext *ctx, JSValueConst this_val)
{
    WasmInstanceData *inst = JS_GetOpaque2(ctx, this_val, js_wasm_instance_class_id);
    if (!inst)
        return JS_EXCEPTION;
    return JS_DupValue(ctx, inst->exports_obj);
}

/* -------------------------------------------------------------------------
 * Promise APIs: WebAssembly.compile / WebAssembly.instantiate
 * ------------------------------------------------------------------------- */

static JSValue settle_or_reject(JSContext *ctx, JSValue val)
{
    JSValue promise;

    if (!JS_IsException(val)) {
        promise = JS_NewSettledPromise(ctx, false, val);
        JS_FreeValue(ctx, val);
        return promise;
    }

    JSValue exc = JS_GetException(ctx);
    if (JS_IsUncatchableError(exc))
        return JS_Throw(ctx, exc);

    promise = JS_NewSettledPromise(ctx, true, exc);
    JS_FreeValue(ctx, exc);
    return promise;
}

static JSValue js_wasm_compile(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv)
{
    JSValue mod;

    if (argc < 1) {
        mod = JS_ThrowTypeError(ctx, "WebAssembly.compile requires 1 argument");
    } else {
        mod = wasm_module_create(ctx, JS_UNDEFINED, argv[0]);
    }
    return settle_or_reject(ctx, mod);
}

static JSValue js_wasm_instantiate(JSContext *ctx, JSValueConst this_val,
                                   int argc, JSValueConst *argv)
{
    JSValueConst import_obj = argc >= 2 ? argv[1] : JS_UNDEFINED;
    JSValue result;

    if (argc < 1) {
        result = JS_ThrowTypeError(ctx,
                                   "WebAssembly.instantiate requires at least 1 argument");
        return settle_or_reject(ctx, result);
    }

    if (JS_GetOpaque(argv[0], js_wasm_module_class_id) != NULL) {
        result = wasm_instance_create(ctx, JS_UNDEFINED, argv[0], import_obj);
        return settle_or_reject(ctx, result);
    }

    JSValue mod = wasm_module_create(ctx, JS_UNDEFINED, argv[0]);
    if (JS_IsException(mod))
        return settle_or_reject(ctx, mod);

    JSValue inst = wasm_instance_create(ctx, JS_UNDEFINED, mod, import_obj);
    if (JS_IsException(inst)) {
        JS_FreeValue(ctx, mod);
        return settle_or_reject(ctx, inst);
    }

    result = JS_NewObject(ctx);
    if (JS_IsException(result)) {
        JS_FreeValue(ctx, mod);
        JS_FreeValue(ctx, inst);
        return settle_or_reject(ctx, result);
    }
    if (JS_DefinePropertyValueStr(ctx, result, "module", mod, JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, inst);
        JS_FreeValue(ctx, result);
        return settle_or_reject(ctx, JS_EXCEPTION);
    }
    if (JS_DefinePropertyValueStr(ctx, result, "instance", inst, JS_PROP_C_W_E) < 0) {
        JS_FreeValue(ctx, result);
        return settle_or_reject(ctx, JS_EXCEPTION);
    }
    return settle_or_reject(ctx, result);
}

/* -------------------------------------------------------------------------
 * Initialization
 * ------------------------------------------------------------------------- */

static const JSCFunctionListEntry js_wasm_module_funcs[] = {
    JS_CFUNC_DEF("exports", 1, js_wasm_module_exports),
    JS_CFUNC_DEF("imports", 1, js_wasm_module_imports),
};

static const JSCFunctionListEntry js_wasm_instance_proto_funcs[] = {
    JS_CGETSET_DEF("exports", js_wasm_instance_get_exports, NULL),
};

static const JSCFunctionListEntry js_wasm_namespace_funcs[] = {
    JS_CFUNC_DEF("validate", 1, js_wasm_validate),
    JS_CFUNC_DEF("compile", 1, js_wasm_compile),
    JS_CFUNC_DEF("instantiate", 1, js_wasm_instantiate),
};

static JSAtom get_to_string_tag_atom(JSContext *ctx, JSValueConst global)
{
    JSValue sym_ctor, tag_sym;
    JSAtom atom = JS_ATOM_NULL;

    sym_ctor = JS_GetPropertyStr(ctx, global, "Symbol");
    if (JS_IsException(sym_ctor))
        return JS_ATOM_NULL;
    tag_sym = JS_GetPropertyStr(ctx, sym_ctor, "toStringTag");
    JS_FreeValue(ctx, sym_ctor);
    if (JS_IsException(tag_sym))
        return JS_ATOM_NULL;
    if (JS_IsSymbol(tag_sym))
        atom = JS_ValueToAtom(ctx, tag_sym);
    JS_FreeValue(ctx, tag_sym);
    return atom;
}

static int define_to_string_tag(JSContext *ctx, JSValueConst obj,
                                JSAtom tag_atom, const char *tag_name)
{
    JSValue str;

    if (tag_atom == JS_ATOM_NULL)
        return 0;
    str = JS_NewString(ctx, tag_name);
    if (JS_IsException(str))
        return -1;
    return JS_DefinePropertyValue(ctx, obj, tag_atom, str, JS_PROP_CONFIGURABLE);
}

static int init_wasm_error_class(JSContext *ctx, JSValueConst wasm_ns,
                                 JSValueConst error_ctor,
                                 JSValueConst error_proto,
                                 JSClassID class_id, const char *name,
                                 int magic)
{
    JSValue proto, ctor;
    JSCFunctionType ft;

    proto = JS_NewObjectProto(ctx, error_proto);
    if (JS_IsException(proto))
        return -1;
    if (JS_DefinePropertyValueStr(ctx, proto, "name", JS_NewString(ctx, name),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0 ||
        JS_DefinePropertyValueStr(ctx, proto, "message", JS_NewString(ctx, ""),
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        JS_FreeValue(ctx, proto);
        return -1;
    }

    ft.generic_magic = wasm_error_constructor;
    ctor = JS_NewCFunction3(ctx, ft.generic, name, 1,
                            JS_CFUNC_constructor_or_func_magic, magic,
                            error_ctor, 0);
    if (JS_IsException(ctor)) {
        JS_FreeValue(ctx, proto);
        return -1;
    }
    if (JS_SetConstructor(ctx, ctor, proto) < 0) {
        JS_FreeValue(ctx, ctor);
        JS_FreeValue(ctx, proto);
        return -1;
    }
    JS_SetClassProto(ctx, class_id, proto);

    if (JS_DefinePropertyValueStr(ctx, wasm_ns, name, ctor,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0)
        return -1;
    return 0;
}

int js_init_host_wasm(JSContext *ctx)
{
    JSRuntime *rt = JS_GetRuntime(ctx);
    JSValue global = JS_UNDEFINED;
    JSValue wasm_ns = JS_UNDEFINED;
    JSValue error_ctor = JS_UNDEFINED;
    JSValue error_proto = JS_UNDEFINED;
    JSValue mod_proto = JS_UNDEFINED;
    JSValue mod_ctor = JS_UNDEFINED;
    JSValue inst_proto = JS_UNDEFINED;
    JSValue inst_ctor = JS_UNDEFINED;
    JSAtom tag_atom = JS_ATOM_NULL;
    int ret = -1;

    if (register_class_once(rt, &js_wasm_module_class_id, &js_wasm_module_class) < 0 ||
        register_class_once(rt, &js_wasm_instance_class_id, &js_wasm_instance_class) < 0 ||
        register_class_once(rt, &js_wasm_compile_error_class_id, &js_wasm_compile_error_class) < 0 ||
        register_class_once(rt, &js_wasm_link_error_class_id, &js_wasm_link_error_class) < 0 ||
        register_class_once(rt, &js_wasm_runtime_error_class_id, &js_wasm_runtime_error_class) < 0) {
        return -1;
    }

    global = JS_GetGlobalObject(ctx);
    tag_atom = get_to_string_tag_atom(ctx, global);

    wasm_ns = JS_NewObject(ctx);
    if (JS_IsException(wasm_ns))
        goto fail;
    if (define_to_string_tag(ctx, wasm_ns, tag_atom, "WebAssembly") < 0)
        goto fail;
    if (JS_SetPropertyFunctionList(ctx, wasm_ns, js_wasm_namespace_funcs,
                                   sizeof(js_wasm_namespace_funcs) /
                                   sizeof(js_wasm_namespace_funcs[0])) < 0)
        goto fail;

    /* Error classes */
    error_ctor = JS_GetPropertyStr(ctx, global, "Error");
    if (!JS_IsObject(error_ctor))
        goto fail;
    error_proto = JS_GetPropertyStr(ctx, error_ctor, "prototype");
    if (!JS_IsObject(error_proto))
        goto fail;

    if (init_wasm_error_class(ctx, wasm_ns, error_ctor, error_proto,
                              js_wasm_compile_error_class_id, "CompileError",
                              WASM_ERR_COMPILE) < 0 ||
        init_wasm_error_class(ctx, wasm_ns, error_ctor, error_proto,
                              js_wasm_link_error_class_id, "LinkError",
                              WASM_ERR_LINK) < 0 ||
        init_wasm_error_class(ctx, wasm_ns, error_ctor, error_proto,
                              js_wasm_runtime_error_class_id, "RuntimeError",
                              WASM_ERR_RUNTIME) < 0) {
        goto fail;
    }

    /* WebAssembly.Module */
    mod_proto = JS_NewObject(ctx);
    if (JS_IsException(mod_proto))
        goto fail;
    if (define_to_string_tag(ctx, mod_proto, tag_atom, "WebAssembly.Module") < 0)
        goto fail;
    mod_ctor = JS_NewCFunction2(ctx, js_wasm_module_ctor, "Module", 1,
                                JS_CFUNC_constructor, 0);
    if (JS_IsException(mod_ctor))
        goto fail;
    if (JS_SetPropertyFunctionList(ctx, mod_ctor, js_wasm_module_funcs,
                                   sizeof(js_wasm_module_funcs) /
                                   sizeof(js_wasm_module_funcs[0])) < 0)
        goto fail;
    if (JS_SetConstructor(ctx, mod_ctor, mod_proto) < 0)
        goto fail;
    JS_SetClassProto(ctx, js_wasm_module_class_id, mod_proto);
    mod_proto = JS_UNDEFINED;
    if (JS_DefinePropertyValueStr(ctx, wasm_ns, "Module", mod_ctor,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        mod_ctor = JS_UNDEFINED;
        goto fail;
    }
    mod_ctor = JS_UNDEFINED;

    /* WebAssembly.Instance */
    inst_proto = JS_NewObject(ctx);
    if (JS_IsException(inst_proto))
        goto fail;
    if (define_to_string_tag(ctx, inst_proto, tag_atom, "WebAssembly.Instance") < 0)
        goto fail;
    if (JS_SetPropertyFunctionList(ctx, inst_proto, js_wasm_instance_proto_funcs,
                                   sizeof(js_wasm_instance_proto_funcs) /
                                   sizeof(js_wasm_instance_proto_funcs[0])) < 0)
        goto fail;
    inst_ctor = JS_NewCFunction2(ctx, js_wasm_instance_ctor, "Instance", 1,
                                 JS_CFUNC_constructor, 0);
    if (JS_IsException(inst_ctor))
        goto fail;
    if (JS_SetConstructor(ctx, inst_ctor, inst_proto) < 0)
        goto fail;
    JS_SetClassProto(ctx, js_wasm_instance_class_id, inst_proto);
    inst_proto = JS_UNDEFINED;
    if (JS_DefinePropertyValueStr(ctx, wasm_ns, "Instance", inst_ctor,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        inst_ctor = JS_UNDEFINED;
        goto fail;
    }
    inst_ctor = JS_UNDEFINED;

    if (JS_DefinePropertyValueStr(ctx, global, "WebAssembly", wasm_ns,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE) < 0) {
        wasm_ns = JS_UNDEFINED;
        goto fail;
    }
    wasm_ns = JS_UNDEFINED;
    ret = 0;

fail:
    if (tag_atom != JS_ATOM_NULL)
        JS_FreeAtom(ctx, tag_atom);
    JS_FreeValue(ctx, inst_ctor);
    JS_FreeValue(ctx, inst_proto);
    JS_FreeValue(ctx, mod_ctor);
    JS_FreeValue(ctx, mod_proto);
    JS_FreeValue(ctx, error_proto);
    JS_FreeValue(ctx, error_ctor);
    JS_FreeValue(ctx, wasm_ns);
    JS_FreeValue(ctx, global);
    return ret;
}

#endif /* ENABLE_HOST_WASM */
