import * as std from "qjs:std";

function assert(cond, msg) {
    if (!cond) {
        throw new Error("Assertion failed: " + (msg || "unknown"));
    }
}

function assertEq(actual, expected, msg) {
    if (!Object.is(actual, expected)) {
        throw new Error(
            `Assertion failed${msg ? " (" + msg + ")" : ""}: expected ${String(expected)}, got ${String(actual)}`
        );
    }
}

function assertThrows(fn, ErrorCtor, expectedName, msg) {
    let threw = false;
    try {
        fn();
    } catch (e) {
        threw = true;
        assert(e instanceof Error, `${msg}: expected Error instance, got ${typeof e}`);
        if (ErrorCtor) {
            assert(
                e instanceof ErrorCtor,
                `${msg}: expected ${ErrorCtor.name}, got ${e && e.constructor && e.constructor.name}: ${e && e.message}`
            );
        }
        if (expectedName) {
            assertEq(e.name, expectedName, `${msg} error.name`);
        }
        assert(typeof e.message === "string" && e.message.length > 0, `${msg} non-empty message`);
        return e;
    }
    assert(threw, `${msg}: expected function to throw`);
}

async function assertRejects(promise, ErrorCtor, expectedName, msg) {
    let rejected = false;
    try {
        await promise;
    } catch (e) {
        rejected = true;
        assert(e instanceof Error, `${msg}: expected Error instance`);
        if (ErrorCtor) {
            assert(
                e instanceof ErrorCtor,
                `${msg}: expected ${ErrorCtor.name}, got ${e && e.constructor && e.constructor.name}: ${e && e.message}`
            );
        }
        if (expectedName) {
            assertEq(e.name, expectedName, `${msg} error.name`);
        }
        assert(typeof e.message === "string" && e.message.length > 0, `${msg} non-empty message`);
        return e;
    }
    assert(rejected, `${msg}: expected promise to reject`);
}

/* Minimal Wasm binary encoder (no external tools required) */
const T_I32 = 0x7f;
const T_I64 = 0x7e;
const T_F64 = 0x7c;

function uleb(n) {
    const out = [];
    let v = n >>> 0;
    do {
        let byte = v & 0x7f;
        v >>>= 7;
        if (v !== 0) byte |= 0x80;
        out.push(byte);
    } while (v !== 0);
    return out;
}

function strBytes(s) {
    const bytes = [];
    for (let i = 0; i < s.length; i++) {
        bytes.push(s.charCodeAt(i));
    }
    return [...uleb(bytes.length), ...bytes];
}

function vec(items) {
    const out = [...uleb(items.length)];
    for (const item of items) {
        for (let i = 0; i < item.length; i++) out.push(item[i]);
    }
    return out;
}

function section(id, payload) {
    return [id, ...uleb(payload.length), ...payload];
}

function funcType(params, results) {
    return [0x60, ...uleb(params.length), ...params, ...uleb(results.length), ...results];
}

function buildWasm({ types = [], imports = [], funcs = [], hasMemory = false, exports = [], codes = [] }) {
    const parts = [0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00];
    if (types.length > 0) parts.push(...section(1, vec(types)));
    if (imports.length > 0) parts.push(...section(2, vec(imports)));
    if (funcs.length > 0) parts.push(...section(3, vec(funcs.map((t) => uleb(t)))));
    if (hasMemory) parts.push(...section(5, vec([[0x00, 0x00]])));
    if (exports.length > 0) {
        parts.push(
            ...section(
                7,
                vec(exports.map(([name, kind, idx]) => [...strBytes(name), kind, ...uleb(idx)]))
            )
        );
    }
    if (codes.length > 0) {
        parts.push(
            ...section(
                10,
                vec(codes.map((body) => {
                    const inner = [0x00, ...body, 0x0b];
                    return [...uleb(inner.length), ...inner];
                }))
            )
        );
    }
    return new Uint8Array(parts);
}

/* Main test module:
   Exports include an unused memory in the middle to verify that skipping
   non-function exports preserves export_idx for subsequent functions. */
const params20 = new Array(20).fill(T_I32);
const sum20Body = [0x20, 0x00];
for (let i = 1; i < 20; i++) {
    sum20Body.push(0x20, i, 0x6a);
}

const mainBytes = buildWasm({
    types: [
        funcType([T_I32, T_I32], [T_I32]),             // 0: (i32, i32) -> i32
        funcType([T_I64, T_I64], [T_I64]),             // 1: (i64, i64) -> i64
        funcType([T_F64, T_F64], [T_F64]),             // 2: (f64, f64) -> f64
        funcType([], []),                              // 3: () -> ()
        funcType([T_I64, T_I64], [T_I64, T_I64]),      // 4: (i64, i64) -> (i64, i64)
        funcType([T_I32, T_I64, T_F64], [T_F64, T_I64, T_I32]), // 5: mixed multi-value
        funcType(params20, [T_I32]),                   // 6: (i32 x 20) -> i32
    ],
    funcs: [0, 1, 1, 2, 3, 4, 5, 0, 3, 6],
    hasMemory: true,
    exports: [
        ["add_i32", 0x00, 0],
        ["memory", 0x02, 0],
        ["add_i64", 0x00, 1],
        ["xor_i64", 0x00, 2],
        ["mul_f64", 0x00, 3],
        ["noop", 0x00, 4],
        ["divmod_i64", 0x00, 5],
        ["swap_mix", 0x00, 6],
        ["div_i32", 0x00, 7],
        ["trap_unreachable", 0x00, 8],
        ["sum20", 0x00, 9],
    ],
    codes: [
        [0x20, 0x00, 0x20, 0x01, 0x6a],                         // add_i32
        [0x20, 0x00, 0x20, 0x01, 0x7c],                         // add_i64
        [0x20, 0x00, 0x20, 0x01, 0x85],                         // xor_i64
        [0x20, 0x00, 0x20, 0x01, 0xa2],                         // mul_f64
        [],                                                     // noop
        [0x20, 0x00, 0x20, 0x01, 0x7f, 0x20, 0x00, 0x20, 0x01, 0x81], // divmod_i64
        [0x20, 0x02, 0x20, 0x01, 0x20, 0x00],                   // swap_mix
        [0x20, 0x00, 0x20, 0x01, 0x6d],                         // div_i32
        [0x00],                                                 // trap_unreachable
        sum20Body,                                              // sum20
    ],
});

const importBytes = buildWasm({
    types: [funcType([T_I32], [T_I32])],
    imports: [[...strBytes("env"), ...strBytes("f"), 0x00, 0x00]],
    funcs: [0],
    exports: [["call_f", 0x00, 1]],
    codes: [[0x20, 0x00, 0x10, 0x00]],
});

const badBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0xff, 0xff, 0xff, 0xff]);

/* 1. Global surface & Error hierarchy */
assert(typeof WebAssembly === "object" && WebAssembly !== null, "WebAssembly global exists");
assertEq(Object.prototype.toString.call(WebAssembly), "[object WebAssembly]", "WebAssembly toStringTag");
assertEq(Object.getPrototypeOf(WebAssembly.CompileError), Error, "CompileError extends Error");
assertEq(Object.getPrototypeOf(WebAssembly.LinkError), Error, "LinkError extends Error");
assertEq(Object.getPrototypeOf(WebAssembly.RuntimeError), Error, "RuntimeError extends Error");

const ce = new WebAssembly.CompileError("bad mod");
assert(ce instanceof WebAssembly.CompileError && ce instanceof Error, "CompileError instanceof");
assertEq(ce.name, "CompileError");
assertEq(ce.message, "bad mod");
assertEq(WebAssembly.RuntimeError("no new").name, "RuntimeError");

/* 2. WebAssembly.validate */
assertEq(WebAssembly.validate(mainBytes), true, "validate valid module");
assertEq(WebAssembly.validate(badBytes), false, "validate invalid module");
assertEq(WebAssembly.validate(new Uint8Array(0)), false, "validate empty bytes");
assertThrows(() => WebAssembly.validate(123), TypeError, "TypeError", "validate non-BufferSource");

/* 3. BufferSource variants (Uint8Array, subarray with byteOffset > 0, ArrayBuffer, DataView) */
const modFromU8 = new WebAssembly.Module(mainBytes);
assert(modFromU8 instanceof WebAssembly.Module, "instanceof Module");

const padded = new Uint8Array(mainBytes.length + 13);
padded.fill(0xaa);
padded.set(mainBytes, 7);
const sub = padded.subarray(7, 7 + mainBytes.length);
assertEq(sub.byteOffset, 7, "subarray byteOffset > 0");
const modFromSub = new WebAssembly.Module(sub);

const modFromAB = new WebAssembly.Module(mainBytes.buffer);
const dv = new DataView(padded.buffer, 7, mainBytes.length);
const modFromDV = new WebAssembly.Module(dv);

assertEq(
    new WebAssembly.Instance(modFromSub).exports.add_i32(10, 32),
    42,
    "subarray module works"
);
assertEq(
    new WebAssembly.Instance(modFromAB).exports.add_i32(1, 2),
    3,
    "ArrayBuffer module works"
);
assertEq(
    new WebAssembly.Instance(modFromDV).exports.add_i32(20, 22),
    42,
    "DataView module works"
);

/* 4. Module.exports / Module.imports */
const exps = WebAssembly.Module.exports(modFromU8);
assertEq(exps.length, 11, "Module.exports count");
assertEq(exps[0].name, "add_i32");
assertEq(exps[0].kind, "function");
assertEq(exps[1].name, "memory");
assertEq(exps[1].kind, "memory");
assertEq(exps[2].name, "add_i64");
assertEq(exps[2].kind, "function");

const impMod = new WebAssembly.Module(importBytes);
const imps = WebAssembly.Module.imports(impMod);
assertEq(imps.length, 1, "Module.imports count");
assertEq(imps[0].module, "env");
assertEq(imps[0].name, "f");
assertEq(imps[0].kind, "function");

/* 5. Instance, exports omission of memory, freeze, and value types */
const inst = new WebAssembly.Instance(modFromU8);
assert(inst instanceof WebAssembly.Instance, "instanceof Instance");
assertEq("memory" in inst.exports, false, "memory export omitted");
assertEq(Object.isFrozen(inst.exports), true, "exports object is frozen");
console.log("exports keys:", Object.keys(inst.exports).join(","));

assertEq(inst.exports.add_i32(100, -58), 42, "i32 add");
assertEq(inst.exports.add_i64(0xffffffffffffffffn, 1n), 0n, "i64 unsigned max wraps to 0n");
assertEq(inst.exports.add_i64(0x7fffffffffffffffn, 1n), -0x8000000000000000n, "i64 signed overflow");
assertEq(
    inst.exports.xor_i64(0xffffffffffffffffn, 0x0f0f0f0f0f0f0f0fn),
    -0x0f0f0f0f0f0f0f10n,
    "i64 xor"
);
assertEq(inst.exports.mul_f64(2.5, 4.0), 10.0, "f64 mul");
assertEq(inst.exports.noop(), undefined, "void return is undefined");

const dm = inst.exports.divmod_i64(17n, 5n);
assert(Array.isArray(dm) && dm.length === 2, "multi-value returns array");
assertEq(dm[0], 3n, "divmod quotient");
assertEq(dm[1], 2n, "divmod remainder");

const mixed = inst.exports.swap_mix(7, -9n, 3.25);
assert(Array.isArray(mixed) && mixed.length === 3, "mixed multi-value array");
assertEq(mixed[0], 3.25, "mixed[0] f64");
assertEq(mixed[1], -9n, "mixed[1] i64");
assertEq(mixed[2], 7, "mixed[2] i32");

const twentyArgs = Array.from({ length: 20 }, (_, i) => i + 1);
assertEq(inst.exports.sum20(...twentyArgs), 210, ">16 args stack overflow fallback");

/* Empty importObject forms are allowed */
assertEq(new WebAssembly.Instance(modFromU8, undefined).exports.add_i32(2, 3), 5);
assertEq(new WebAssembly.Instance(modFromU8, {}).exports.add_i32(2, 3), 5);

/* 6. GC lifetime test: destructured export without holding Instance */
{
    const { add_i32, add_i64 } = new WebAssembly.Instance(
        new WebAssembly.Module(mainBytes)
    ).exports;
    for (let i = 0; i < 5; i++) {
        new Array(1000).fill(i);
        std.gc();
    }
    assertEq(add_i32(19, 23), 42, "destructured add_i32 survives std.gc()");
    assertEq(add_i64(0xffffffffffffffffn, 2n), 1n, "destructured add_i64 survives std.gc()");
}
std.gc();

/* 7. Promise APIs */
const compiledMod = await WebAssembly.compile(mainBytes);
assert(compiledMod instanceof WebAssembly.Module, "compile resolves to Module");

const instFromMod = await WebAssembly.instantiate(compiledMod);
assert(instFromMod instanceof WebAssembly.Instance, "instantiate(Module) resolves to Instance");
assertEq(instFromMod.exports.add_i32(6, 7), 13);

const instFromModEmptyImp = await WebAssembly.instantiate(compiledMod, {});
assertEq(instFromModEmptyImp.exports.add_i32(6, 7), 13);

const pair = await WebAssembly.instantiate(mainBytes);
assert(pair.module instanceof WebAssembly.Module, "instantiate(bytes).module");
assert(pair.instance instanceof WebAssembly.Instance, "instantiate(bytes).instance");
assertEq(pair.instance.exports.add_i32(11, 31), 42);

/* 8. Error handling */
assertThrows(() => WebAssembly.Module(mainBytes), TypeError, "TypeError", "Module without new");
assertThrows(() => WebAssembly.Instance(modFromU8), TypeError, "TypeError", "Instance without new");
assertThrows(() => new WebAssembly.Instance({}), TypeError, "TypeError", "Instance with non-Module");
assertThrows(() => WebAssembly.Module.exports({}), TypeError, "TypeError", "Module.exports with non-Module");
assertThrows(() => WebAssembly.Module.imports({}), TypeError, "TypeError", "Module.imports with non-Module");
assertThrows(
    () => new WebAssembly.Instance(modFromU8, { env: {} }),
    TypeError,
    "TypeError",
    "non-empty importObject"
);
assertThrows(
    () => new WebAssembly.Instance(modFromU8, null),
    TypeError,
    "TypeError",
    "null importObject"
);
assertThrows(
    () => new WebAssembly.Module(badBytes),
    WebAssembly.CompileError,
    "CompileError",
    "bad wasm module"
);
assertThrows(
    () => new WebAssembly.Instance(impMod),
    WebAssembly.LinkError,
    "LinkError",
    "missing import LinkError"
);
assertThrows(
    () => inst.exports.div_i32(10, 0),
    WebAssembly.RuntimeError,
    "RuntimeError",
    "integer divide by zero RuntimeError"
);
assertThrows(
    () => inst.exports.trap_unreachable(),
    WebAssembly.RuntimeError,
    "RuntimeError",
    "unreachable RuntimeError"
);
assertThrows(
    () => inst.exports.add_i64(1, 2),
    TypeError,
    "TypeError",
    "passing number to i64 param"
);
assertThrows(
    () => inst.exports.add_i32(1n, 2n),
    TypeError,
    "TypeError",
    "passing BigInt to i32 param"
);

await assertRejects(
    WebAssembly.compile(badBytes),
    WebAssembly.CompileError,
    "CompileError",
    "compile(badBytes) rejects"
);
await assertRejects(
    WebAssembly.instantiate(impMod),
    WebAssembly.LinkError,
    "LinkError",
    "instantiate(impMod) rejects"
);
await assertRejects(
    WebAssembly.instantiate(mainBytes, { env: { x: 1 } }),
    TypeError,
    "TypeError",
    "instantiate(bytes, nonEmpty) rejects"
);

console.log("host-wasm test ok");
