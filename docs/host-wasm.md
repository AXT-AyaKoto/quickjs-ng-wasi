# Host WebAssembly Bridge 仕様 (`host_wasm`)

`qjs-host-wasm.wasm` に対してホスト側（ブラウザの Web Worker や Node.js など）から WebAssembly ランタイムを提供するための仕様です。

## 概要とビルド成果物

`ENABLE_HOST_WASM=ON` でビルドすると、QuickJS-NG 内の `globalThis.WebAssembly` が有効になり、コンパイル・インスタンス化・関数呼び出しを import module `"host_wasm"` 経由でホスト側の WebAssembly ランタイムへ委譲します。

| ビルド設定 | 出力ファイル | import module | 用途 |
|---|---|---|---|
| `ENABLE_HOST_WASM=OFF`（既定） | `dist/qjs.wasm` | `wasi_snapshot_preview1` のみ | 純粋な WASI 環境向け |
| `ENABLE_HOST_WASM=ON` | `dist/qjs-host-wasm.wasm` | `wasi_snapshot_preview1`, `host_wasm` | ホスト Wasm ブリッジ有効 |

それぞれの SHA-256 チェックサム（`dist/qjs.wasm.sha256`、`dist/qjs-host-wasm.wasm.sha256`）も同時に出力されます。

---

## ゲスト側 JS API (`globalThis.WebAssembly`)

QuickJS-NG 側で公開される API は次のとおりです。

- `WebAssembly.CompileError` / `WebAssembly.LinkError` / `WebAssembly.RuntimeError`（`Error` 継承、`name` は各クラス名）
- `WebAssembly.validate(bytes)` → `boolean`
- `WebAssembly.Module`:
  - `new WebAssembly.Module(bytes)`（`new` なし呼び出しは `TypeError`）
  - `WebAssembly.Module.exports(module)` → `{ name, kind }[]`
  - `WebAssembly.Module.imports(module)` → `{ module, name, kind }[]`
- `WebAssembly.Instance`:
  - `new WebAssembly.Instance(module, importObject?)`（`new` なし呼び出しは `TypeError`）
  - `instance.exports`（`Object.freeze` 済みの読み取り専用オブジェクト）
- `WebAssembly.compile(bytes)` → `Promise<WebAssembly.Module>`
- `WebAssembly.instantiate(bytesOrModule, importObject?)` → `Promise<WebAssembly.Instance | { module, instance }>`

### 入力・挙動の制約

- **`BufferSource`**: `ArrayBuffer`、各種 TypedArray、`DataView` を受け付けます（`subarray()` 等による `byteOffset > 0` のビューも含む）。
- **`importObject`**: 省略、`undefined`、または own enumerable key が 0 個のオブジェクトのみ許容します。非空のオブジェクトを渡すと `TypeError("WebAssembly importObject is not supported in this runtime")`、オブジェクト以外の非 `undefined` 値を渡すと `TypeError` を投げます。
- **`instance.exports`**: `kind === "function"` のエントリだけをラッパー関数として登録します。`memory` / `table` / `global` 等の非関数 export がモジュールに含まれていても、エラーにはせず `instance.exports` から省略します。
- **対象外**: `WebAssembly.Memory` / `Table` / `Global` の生成・読み書き、非空の `importObject` によるホスト関数やメモリのインポート、ホストから QuickJS への再入コールバックには対応していません。

---

## ホストブリッジ ABI (`import module: "host_wasm"`)

`qjs-host-wasm.wasm` をインスタンス化する際、`importObject.host_wasm` に以下の 9 関数をすべて渡す必要があります。

### 1. 引数・戻り値の表現 (`HostWasmVal`: 16 バイト固定長・Little-Endian)

`instance_call` の引数配列と戻り値配列には、1 要素あたり 16 バイトの `HostWasmVal` 構造体を使います。

| オフセット | サイズ | フィールド | 型 | 内容 |
|---|---|---|---|---|
| `0` | 4 B | `tag` | `uint32` | `0` = `undefined`, `1` = number (`f64`), `2` = BigInt (`i64`) |
| `4` | 4 B | `reserved` | `uint32` | `0` 固定 |
| `8` | 8 B | `u.f64` / `u.i64` | `f64` / `i64` | `tag === 1` のとき IEEE-754 `f64`、`tag === 2` のとき 2 の補数 `int64` |

QuickJS とホストの間の変換規則は次のとおりです。

- **QuickJS → ホスト**
  - `BigInt` → `tag = 2`、64 bit ラップした符号付き 64 bit 整数（`JS_ToBigInt64` による `mod 2^64`、例: `0xffffffffffffffffn` は `-1n` のビット表現として渡る）
  - `undefined` → `tag = 0`、`u.i64 = 0`
  - それ以外 → `tag = 1`、`JS_ToFloat64` で数値変換（失敗時は JS 例外）
- **ホスト → QuickJS**
  - 戻り値個数 `0` → `undefined`
  - 戻り値個数 `1` → `tag === 0` なら `undefined`、`1` なら `number`、`2` なら `BigInt`（符号付き 64 bit）
  - 戻り値個数 `N >= 2`（multi-value return）→ 長さ `N` の配列に変換（C 側は最大 16 要素のスタックバッファ `ret_cap = 16` を渡す）

### 2. エラーコードとエラーメッセージ取得

ホスト関数が負の `int32` を返したとき、C 側は `last_error_len()` と `last_error_read()` を呼んで直前の UTF-8 エラーメッセージを取得し、次の対応表に従って JS 例外を投げます。

| 戻り値 | QuickJS で投げられる例外型 | 主な用途 |
|---|---|---|
| `-1` | `WebAssembly.CompileError` | 不正な Wasm バイナリ |
| `-2` | `WebAssembly.LinkError` | インポート不足などリンク失敗 |
| `-3` | `WebAssembly.RuntimeError` | Wasm トラップ（`unreachable`、0 除算等） |
| `-4` | `TypeError` | 引数型不一致（`i64` に `number` 等）、不正ハンドル |
| `-5` | `RangeError` | `ret_cap` 超過など範囲外 |
| `-6` | `Error` | その他のホストエラー |

### 3. ハンドル管理と GC 寿命

- `module_new` と `instance_new` は `>= 1` の `int32` ハンドルを返します。モジュールハンドルとインスタンスハンドルで番号空間を共有し（または連番で重複しないようにし）、`handle_drop(handle)` で解放できるようにしてください。
- QuickJS 側で `Module` / `Instance` が GC されたとき（およびランタイム終了時）に finalizer から `handle_drop(handle)` が呼ばれます。
- `instance.exports` の各ラッパー関数は `Instance` オブジェクトへの強参照を保持するため、`const { solve } = new WebAssembly.Instance(mod).exports;` のように `Instance` 自体を変数に残さなくても `solve` が生きている間はハンドルが解放されません。

### 4. インポート関数一覧（全 9 個）

実装本体は [src/host_wasm.c](../src/host_wasm.c) にあります。

| 関数名 | シグネチャ（Wasm ABI） | 戻り値と仕様 |
|---|---|---|
| `validate` | `(bytes_ptr: i32, bytes_len: i32) -> i32` | 有効な Wasm なら `1`、無効なら `0`。エラー時は `< 0` |
| `module_new` | `(bytes_ptr: i32, bytes_len: i32) -> i32` | `WebAssembly.Module` をコンパイルし `module_handle >= 1` を返す。失敗時は `< 0`（主に `-1`） |
| `module_exports_json` | `(mod_handle: i32, out_ptr: i32, out_cap: i32) -> i32` | `[{"name":...,"kind":...}]` 形式の UTF-8 JSON に必要なバイト長 `needed >= 0` を返す。`needed <= out_cap` のときのみ `out_ptr` に書き込む（不足時は C 側が再確保して再呼び出しする）。失敗時は `< 0` |
| `module_imports_json` | `(mod_handle: i32, out_ptr: i32, out_cap: i32) -> i32` | `[{"module":...,"name":...,"kind":...}]` 形式について `module_exports_json` と同じ規約 |
| `instance_new` | `(mod_handle: i32) -> i32` | モジュールをインスタンス化し、**`WebAssembly.Module.exports(mod)` と同じ順序**の export 一覧を紐づけて `inst_handle >= 1` を返す。失敗時は `< 0` |
| `instance_call` | `(inst_handle: i32, export_idx: i32, args_ptr: i32, argc: i32, ret_ptr: i32, ret_cap: i32) -> i32` | `export_idx` 番目（`module_exports_json` 配列のインデックス一致）の関数を実行し、戻り値個数 `N >= 0` を返す。`N > ret_cap` なら `-5`（`RangeError`）、実行失敗時は `< 0` |
| `handle_drop` | `(handle: i32) -> void` | 指定されたハンドルを解放する |
| `last_error_len` | `() -> i32` | 直前のエラーメッセージの UTF-8 バイト長を返す（なければ `0`） |
| `last_error_read` | `(out_ptr: i32, out_cap: i32) -> i32` | 直前のエラーメッセージを最大 `out_cap` バイト `out_ptr` に書き込み、書き込んだバイト数を返す |

---

## ホスト実装時の注意点

- **毎回最新の `memory.buffer` を参照する**: QuickJS 実行中に `memory.grow` が起きると、以前の `ArrayBuffer` やビューは detached になります。`Uint8Array` や `DataView` はキャッシュせず、各ホスト関数呼び出しの中で `instance.exports.memory.buffer` から取得してください。
- **ポインタ・長さの符号なし変換**: Wasm の `i32` は JS 上では符号付き 32 bit 整数として渡ることがあるため、ポインタやバイト長・容量には `>>> 0` を付けて扱ってください。
- **`LinkError` の扱い（ブラウザ / V8）**: ブラウザや Node.js で `new WebAssembly.Instance(mod, {})` をそのまま呼ぶと、import を要求するモジュールに対して `importObject[imp.module]` が `undefined` になるため、V8 は `WebAssembly.LinkError` ではなく `TypeError` を投げます。`LinkError` としてゲスト側へ返したい場合は、`WebAssembly.Module.imports(mod)` のモジュール名に対して空オブジェクト `{}` を詰めたスタブを渡してインスタンス化してください。
- **Node.js `node:wasi` を x86_64 Linux で使う場合**: Node.js 22 の x86_64 Linux 環境では、`wasi.getImportObject()` を直接 `WebAssembly.instantiate` に渡すと V8 Fast API 呼び出し中の GC 発火によりセグメンテーションフォルトを起こす既知の問題（`nodejs/node#46777`, `#53087`）があります。テスト実装の `getSafeWasiImportObject` のように各 WASI 関数を通常の JS 関数でラップすると回避できます。

---

## 最小実装例（JavaScript ホスト）

完全な動作確認済みの実装は [test/host-wasm.test.mjs](../test/host-wasm.test.mjs) を参照してください。最小限の骨格は次のとおりです。

```js
function createHostWasm(getMemory) {
  const encoder = new TextEncoder();
  const handles = new Map();
  let nextHandle = 1;
  let lastError = new Uint8Array(0);

  const setError = (err) => {
    lastError = encoder.encode(err?.message ?? String(err));
    if (err instanceof WebAssembly.CompileError) return -1;
    if (err instanceof WebAssembly.LinkError) return -2;
    if (err instanceof WebAssembly.RuntimeError) return -3;
    if (err instanceof TypeError) return -4;
    if (err instanceof RangeError) return -5;
    return -6;
  };

  const readBytes = (ptr, len) =>
    new Uint8Array(getMemory().buffer, ptr >>> 0, len >>> 0).slice();

  const writeUtf8 = (str, outPtr, outCap) => {
    const bytes = encoder.encode(str);
    if (bytes.length <= (outCap >>> 0)) {
      new Uint8Array(getMemory().buffer, outPtr >>> 0, bytes.length).set(bytes);
    }
    return bytes.length;
  };

  return {
    validate(ptr, len) {
      try {
        return WebAssembly.validate(readBytes(ptr, len)) ? 1 : 0;
      } catch (e) {
        return setError(e);
      }
    },
    module_new(ptr, len) {
      try {
        const mod = new WebAssembly.Module(readBytes(ptr, len));
        const exportsList = WebAssembly.Module.exports(mod);
        const importsList = WebAssembly.Module.imports(mod);
        const handle = nextHandle++;
        handles.set(handle, {
          kind: "module",
          mod,
          exportsList,
          exportsJson: JSON.stringify(exportsList),
          importsJson: JSON.stringify(importsList),
        });
        return handle;
      } catch (e) {
        return setError(e);
      }
    },
    module_exports_json(modHandle, outPtr, outCap) {
      const entry = handles.get(modHandle);
      if (!entry || entry.kind !== "module") return setError(new TypeError("Invalid module handle"));
      return writeUtf8(entry.exportsJson, outPtr, outCap);
    },
    module_imports_json(modHandle, outPtr, outCap) {
      const entry = handles.get(modHandle);
      if (!entry || entry.kind !== "module") return setError(new TypeError("Invalid module handle"));
      return writeUtf8(entry.importsJson, outPtr, outCap);
    },
    instance_new(modHandle) {
      const entry = handles.get(modHandle);
      if (!entry || entry.kind !== "module") return setError(new TypeError("Invalid module handle"));
      try {
        const instance = new WebAssembly.Instance(entry.mod, {});
        const handle = nextHandle++;
        handles.set(handle, {
          kind: "instance",
          exportsList: entry.exportsList.map((e) =>
            e.kind === "function" ? instance.exports[e.name] : null
          ),
        });
        return handle;
      } catch (e) {
        return setError(e);
      }
    },
    instance_call(instHandle, exportIdx, argsPtr, argc, retPtr, retCap) {
      const entry = handles.get(instHandle);
      if (!entry || entry.kind !== "instance") return setError(new TypeError("Invalid instance handle"));
      const fn = entry.exportsList[exportIdx >>> 0];
      if (typeof fn !== "function") return setError(new TypeError("Export is not a function"));

      const dv = new DataView(getMemory().buffer);
      const args = new Array(argc >>> 0);
      for (let i = 0; i < (argc >>> 0); i++) {
        const base = (argsPtr >>> 0) + i * 16;
        const tag = dv.getUint32(base, true);
        args[i] = tag === 0 ? undefined : tag === 2 ? dv.getBigInt64(base + 8, true) : dv.getFloat64(base + 8, true);
      }

      let res;
      try {
        res = fn(...args);
      } catch (e) {
        return setError(e);
      }

      if (res === undefined) return 0;
      const values = Array.isArray(res) ? res : [res];
      if (values.length > (retCap >>> 0)) return setError(new RangeError("Return count exceeds capacity"));

      const outDv = new DataView(getMemory().buffer);
      for (let i = 0; i < values.length; i++) {
        const base = (retPtr >>> 0) + i * 16;
        const v = values[i];
        outDv.setUint32(base + 4, 0, true);
        if (v === undefined) {
          outDv.setUint32(base, 0, true);
          outDv.setBigInt64(base + 8, 0n, true);
        } else if (typeof v === "bigint") {
          outDv.setUint32(base, 2, true);
          outDv.setBigInt64(base + 8, v, true);
        } else {
          outDv.setUint32(base, 1, true);
          outDv.setFloat64(base + 8, Number(v), true);
        }
      }
      return values.length;
    },
    handle_drop(handle) {
      handles.delete(handle);
    },
    last_error_len() {
      return lastError.length;
    },
    last_error_read(outPtr, outCap) {
      const n = Math.min(lastError.length, outCap >>> 0);
      if (n > 0) new Uint8Array(getMemory().buffer, outPtr >>> 0, n).set(lastError.subarray(0, n));
      return n;
    },
  };
}
```
