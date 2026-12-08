# Ownership and invalidation cleanup — 2026-12-08

This cleanup fixes confirmed defects in shared reference ownership, subgrid
layout handoff and Unity model-selection caching. Work began on December 5;
the integrated checks and documentation were completed on December 8.
Baseline is `c04065fd`; the [JSON receipt](deep-cleanup-20261208.json) records
exact sources, binaries and evidence hashes. Raw local evidence is retained
under `.utmp/deep-cleanup-20261205/`.

| Finding | Owning fix | Failing evidence |
|---|---|---|
| Copying or moving a `Ref` from a member of its current object read that member after freeing its owner | Capture/retain the copy source or detach the move source before releasing the old owner | Separate Clang ASan copy and move probes report heap-use-after-free |
| Reset exposed the old owning pointer during destruction | Clear the stored pointer before releasing the object | Destructor observation check fails on baseline |
| Unconsumed subgrid tracks survived in a thread-local map keyed only by recyclable box ID | Replace the map with a one-shot scoped handoff carrying tree and box identity; ignored handoffs die with the child-layout call | A block item with an ignored subgrid property changes the next document's standalone grid; two geometry checks fail |
| Reinstalling a Unity binding adapter reused handles from the previous document when its version matched | Dispose/reinstall clears document-local model handles and their version | Both direct reinstall and dispose/reinstall tests fail |
| Adding `data-model` to an existing control did not invalidate its selection cache | Core model-selection version includes topology and model metadata; Unity keys its cache on that version | Third Unity regression fails while topology correctly remains unchanged |

The core fixes reach both native hosts. Godot already enumerates current model
elements when applying models and did not have Unity's selection cache defect.
There is no duplicate Godot invalidation implementation. ABI minor **46** adds
`weva_document_model_structure_version`, returning zero for a null document.
Versions and handles remain document-local; switching owners still invalidates
the cache. Unity bindings are regenerated: **145 functions, 15 structs, 10 enums**.

## Verification

- Complete qualified `check.sh --release`: **22 GCC CTest suites** and
  **24 Clang ASan/UBSan suites** pass. Main suite counts remain
  **809,530 / 809,524**; the sanitizer configuration retains its six-check
  small-stack exclusion. The new ownership suite passes **49 checks** in
  GCC, Clang sanitizers and MSVC.
- All **341 tracked Chrome layout captures** pass the 1.5 px ceiling.
  Live behavior checks pass 69 scripts, with the same known IME exception
  and zero unexpected failures. The scoped pinned Chrome subgrid reference
  confirms both standalone items are 300 px wide, with the second at y=10.
- Both Windows native hosts were rebuilt. Unity 6000.4.1f1 full EditMode:
  **262 passes, two environment-gated inconclusive, zero failures**.
  The original binding class baseline was 12 passes and three failures.
  Mono development player: **7/7**. Real native plugin load/decode/unload passes.
- Godot font checks pass **19,833**; Unicode, backend, install/export and
  affected scene gates pass with the qualified patched Linux editor/templates,
  private Xvfb and software rendering. Installed host source/binary metadata
  matches the final native inputs. Unity player RGBA captures match the prior
  verified set.

The old failing ASan logs, geometry checks and Unity XML are preserved. An early
test build used a nonexistent remove-attribute function; the corrected test uses
the existing set-attribute-with-null API. A shell quoting mistake also produced
`baseline-.log`; the retained per-mode Bash script then captured the correct
separate failures. Neither failed attempt supplies passing runtime evidence.

No speedup, whole-process memory reduction, new physical input acceptance,
external host SDK adoption, hardware GPU soak, IL2CPP/release stripping or additional
platform certification is claimed. Historical receipts remain unchanged.
See [product readiness](../PRODUCT_READINESS.md) for adoption limits and
[the reimplementation guide](../REIMPLEMENTATION_GUIDE.md) for the architecture.
