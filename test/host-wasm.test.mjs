import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { WASI } from "node:wasi";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const rootDir = path.resolve(__dirname, "..");
const testDir = path.join(rootDir, "test");

const EXPECTED_HOST_WASM_IMPORTS = [
    "validate",
    "module_new",
    "module_exports_json",
    "module_imports_json",
    "instance_new",
    "instance_call",
    "handle_drop",
    "last_error_len",
    "last_error_read",
];

function createHostWasmBridge(getMemory) {
    const encoder = new TextEncoder();
    const handles = new Map();
    let nextHandle = 1;
    let lastErrorBytes = new Uint8Array(0);

    function setError(err) {
        const msg = err && err.message ? String(err.message) : String(err);
        lastErrorBytes = encoder.encode(msg);
        if (err instanceof WebAssembly.CompileError) return -1;
        if (err instanceof WebAssembly.LinkError) return -2;
        if (err instanceof WebAssembly.RuntimeError) return -3;
        if (err instanceof TypeError) return -4;
        if (err instanceof RangeError) return -5;
        return -6;
    }

    function sliceBytes(ptr, len) {
        const mem = getMemory();
        const u8 = new Uint8Array(mem.buffer, ptr >>> 0, len >>> 0);
        return u8.slice();
    }

    function writeJson(jsonStr, outPtr, outCap) {
        const encoded = encoder.encode(jsonStr);
        if (encoded.length <= (outCap >>> 0)) {
            const mem = getMemory();
            new Uint8Array(mem.buffer, outPtr >>> 0, encoded.length).set(encoded);
        }
        return encoded.length;
    }

    const imports = {
        validate(bytesPtr, bytesLen) {
            try {
                return WebAssembly.validate(sliceBytes(bytesPtr, bytesLen)) ? 1 : 0;
            } catch (e) {
                return setError(e);
            }
        },
        module_new(bytesPtr, bytesLen) {
            try {
                const mod = new WebAssembly.Module(sliceBytes(bytesPtr, bytesLen));
                const exportsList = WebAssembly.Module.exports(mod);
                const importsList = WebAssembly.Module.imports(mod);
                const handle = nextHandle++;
                handles.set(handle, {
                    kind: "module",
                    mod,
                    exportsJson: JSON.stringify(exportsList),
                    importsJson: JSON.stringify(importsList),
                    exportsList,
                    importsList,
                });
                return handle;
            } catch (e) {
                return setError(e);
            }
        },
        module_exports_json(modHandle, outPtr, outCap) {
            const entry = handles.get(modHandle);
            if (!entry || entry.kind !== "module") {
                return setError(new TypeError("Invalid module handle"));
            }
            return writeJson(entry.exportsJson, outPtr, outCap);
        },
        module_imports_json(modHandle, outPtr, outCap) {
            const entry = handles.get(modHandle);
            if (!entry || entry.kind !== "module") {
                return setError(new TypeError("Invalid module handle"));
            }
            return writeJson(entry.importsJson, outPtr, outCap);
        },
        instance_new(modHandle) {
            const entry = handles.get(modHandle);
            if (!entry || entry.kind !== "module") {
                return setError(new TypeError("Invalid module handle"));
            }
            try {
                const importStubs = {};
                for (const imp of entry.importsList) {
                    if (!Object.hasOwn(importStubs, imp.module)) {
                        Object.defineProperty(importStubs, imp.module, {
                            value: {},
                            enumerable: true,
                            configurable: true,
                            writable: true,
                        });
                    }
                }
                const instance = new WebAssembly.Instance(entry.mod, importStubs);
                const handle = nextHandle++;
                handles.set(handle, {
                    kind: "instance",
                    instance,
                    exportsList: entry.exportsList.map((exp) => ({
                        name: exp.name,
                        kind: exp.kind,
                        fn: exp.kind === "function" ? instance.exports[exp.name] : null,
                    })),
                });
                return handle;
            } catch (e) {
                return setError(e);
            }
        },
        instance_call(instHandle, exportIdx, argsPtr, argc, retPtr, retCap) {
            const entry = handles.get(instHandle);
            if (!entry || entry.kind !== "instance") {
                return setError(new TypeError("Invalid instance handle"));
            }
            const exp = entry.exportsList[exportIdx >>> 0];
            if (!exp || exp.kind !== "function" || typeof exp.fn !== "function") {
                return setError(new TypeError("Export is not a function"));
            }

            const mem = getMemory();
            const dv = new DataView(mem.buffer);
            const args = new Array(argc >>> 0);
            for (let i = 0; i < (argc >>> 0); i++) {
                const base = (argsPtr >>> 0) + i * 16;
                const tag = dv.getUint32(base, true);
                if (tag === 0) {
                    args[i] = undefined;
                } else if (tag === 1) {
                    args[i] = dv.getFloat64(base + 8, true);
                } else if (tag === 2) {
                    args[i] = dv.getBigInt64(base + 8, true);
                } else {
                    return setError(new TypeError(`Unknown HostWasmVal tag: ${tag}`));
                }
            }

            let res;
            try {
                res = exp.fn(...args);
            } catch (e) {
                return setError(e);
            }

            const outDv = new DataView(getMemory().buffer);
            const cap = retCap >>> 0;

            function writeVal(slotIdx, val) {
                const base = (retPtr >>> 0) + slotIdx * 16;
                outDv.setUint32(base + 4, 0, true);
                if (val === undefined) {
                    outDv.setUint32(base, 0, true);
                    outDv.setBigInt64(base + 8, 0n, true);
                } else if (typeof val === "bigint") {
                    outDv.setUint32(base, 2, true);
                    outDv.setBigInt64(base + 8, val, true);
                } else {
                    outDv.setUint32(base, 1, true);
                    outDv.setFloat64(base + 8, Number(val), true);
                }
            }

            if (Array.isArray(res)) {
                if (res.length > cap) {
                    return setError(new RangeError("Return value count exceeds capacity"));
                }
                for (let i = 0; i < res.length; i++) {
                    writeVal(i, res[i]);
                }
                return res.length;
            }
            if (res === undefined) {
                return 0;
            }
            if (cap < 1) {
                return setError(new RangeError("Return capacity is 0"));
            }
            writeVal(0, res);
            return 1;
        },
        handle_drop(handle) {
            handles.delete(handle);
        },
        last_error_len() {
            return lastErrorBytes.length;
        },
        last_error_read(outPtr, outCap) {
            const n = Math.min(lastErrorBytes.length, outCap >>> 0);
            if (n > 0) {
                const mem = getMemory();
                new Uint8Array(mem.buffer, outPtr >>> 0, n).set(lastErrorBytes.subarray(0, n));
            }
            return n;
        },
    };

    return { imports, handles };
}

/* Workaround for nodejs/node#46777 & #53087 on x86_64 Linux (Node 22):
   Wrapping WASI import functions avoids V8 direct Wasm-to-FastCallback calls
   (where uvwasi allocations via AdjustAmountOfExternalAllocatedMemory can
   trigger GC mid-fast-call and segfault), forcing the GC-safe SlowCallback path.
   Converting number args with `>>> 0` also avoids Node 22 SlowCallback's
   IsUint32 check rejecting high-bit i32 values. */
function getSafeWasiImportObject(wasi) {
    const raw = wasi.getImportObject();
    const out = {};
    for (const [nsName, ns] of Object.entries(raw)) {
        const wrappedNs = {};
        for (const [fnName, fn] of Object.entries(ns)) {
            wrappedNs[fnName] =
                typeof fn === "function"
                    ? (...args) => fn(...args.map((a) => (typeof a === "number" ? a >>> 0 : a)))
                    : fn;
        }
        out[nsName] = wrappedNs;
    }
    return out;
}

async function runQjs(wasmModule, scriptArg, extraImports = {}) {
    const wasi = new WASI({
        version: "preview1",
        args: ["qjs.wasm", "--shim-dir", "/shims", scriptArg],
        preopens: { "/": testDir },
        returnOnExit: true,
    });

    const instance = await WebAssembly.instantiate(wasmModule, {
        ...getSafeWasiImportObject(wasi),
        ...extraImports,
    });
    const exitCode = wasi.start(instance);
    return { exitCode, instance };
}

/* 1. Verify default build (dist/qjs.wasm) has only wasi_snapshot_preview1 imports */
{
    const qjsBytes = readFileSync(path.join(rootDir, "dist", "qjs.wasm"));
    const qjsMod = await WebAssembly.compile(qjsBytes);
    const modNames = new Set(WebAssembly.Module.imports(qjsMod).map((i) => i.module));
    assert.deepEqual([...modNames], ["wasi_snapshot_preview1"]);

    const { exitCode } = await runQjs(qjsMod, "/smoke.js");
    assert.equal(exitCode, 0, "dist/qjs.wasm smoke.js should exit 0");
}

/* 2. Verify host-wasm build (dist/qjs-host-wasm.wasm) imports & full test suite */
{
    const qjsHostBytes = readFileSync(path.join(rootDir, "dist", "qjs-host-wasm.wasm"));
    const qjsHostMod = await WebAssembly.compile(qjsHostBytes);
    const allImports = WebAssembly.Module.imports(qjsHostMod);
    const modNames = new Set(allImports.map((i) => i.module));
    assert.deepEqual(
        [...modNames].sort(),
        ["host_wasm", "wasi_snapshot_preview1"],
        "qjs-host-wasm.wasm should import only wasi_snapshot_preview1 and host_wasm"
    );

    const hostWasmNames = allImports
        .filter((i) => i.module === "host_wasm")
        .map((i) => i.name)
        .sort();
    assert.deepEqual(
        hostWasmNames,
        [...EXPECTED_HOST_WASM_IMPORTS].sort(),
        "qjs-host-wasm.wasm should import the exact 9 host_wasm ABI functions"
    );

    /* Smoke test on host-wasm build */
    {
        let instanceRef = null;
        const bridge = createHostWasmBridge(() => instanceRef.exports.memory);
        const wasi = new WASI({
            version: "preview1",
            args: ["qjs-host-wasm.wasm", "--shim-dir", "/shims", "/smoke.js"],
            preopens: { "/": testDir },
            returnOnExit: true,
        });
        instanceRef = await WebAssembly.instantiate(qjsHostMod, {
            ...getSafeWasiImportObject(wasi),
            host_wasm: bridge.imports,
        });
        const exitCode = wasi.start(instanceRef);
        assert.equal(exitCode, 0, "dist/qjs-host-wasm.wasm smoke.js should exit 0");
    }

    /* Full WebAssembly bridge test suite */
    {
        let instanceRef = null;
        const bridge = createHostWasmBridge(() => instanceRef.exports.memory);
        const wasi = new WASI({
            version: "preview1",
            args: ["qjs-host-wasm.wasm", "--shim-dir", "/shims", "/host-wasm.js"],
            preopens: { "/": testDir },
            returnOnExit: true,
        });
        instanceRef = await WebAssembly.instantiate(qjsHostMod, {
            ...getSafeWasiImportObject(wasi),
            host_wasm: bridge.imports,
        });
        const exitCode = wasi.start(instanceRef);
        assert.equal(exitCode, 0, "dist/qjs-host-wasm.wasm host-wasm.js should exit 0");
        assert.equal(
            bridge.handles.size,
            0,
            `All host handles must be dropped on shutdown (remaining: ${bridge.handles.size})`
        );
    }
}

console.log("all node host-wasm assertions passed");
