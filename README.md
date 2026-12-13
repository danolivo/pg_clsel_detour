# pg_clsel_detour

An experimental PostgreSQL module that intercepts the planner's
`clauselist_selectivity_ext()` in an already-built server binary,
with no core patch and no rebuild. The detour sees whole clause lists,
so it can estimate several join clauses together. A per-operator
estimator (`oprrest`/`oprjoin`) sees only one clause at a time.

> **For test stands only.** The module rewrites machine code of the
> running server. Do not load it into a production system.

## Why `_ext` and not `clauselist_selectivity()`

`clauselist_selectivity()` is a thin wrapper:

```
endbr64
mov    $0x1,%r9d
jmp    clauselist_selectivity_ext
```

In a build with `-flto`, the link-time optimiser removes the wrapper
from every caller. `calc_joinrel_size_estimate()`,
`get_parameterized_baserel_size()`, `btcostestimate()`,
`genericcostestimate()` and the rest call `clauselist_selectivity_ext()`
directly, so a detour on the wrapper would catch nothing.

Defining a function with the same name in a loadable module does not
work either. Calls inside the `postgres` executable are bound at link
time as direct `call rel32` instructions. They never go through the
PLT, so neither `dlopen()` nor `LD_PRELOAD` can interpose them.

## How it works

1. `_PG_init()` finds the target with `dlsym(RTLD_DEFAULT, ...)`. The
   server is linked with `--export-dynamic`.
2. The first 14 bytes of the target are compared with an expected
   pattern. If they do not match, the module emits a WARNING and
   patches nothing.
3. A trampoline page receives those 14 bytes, followed by a jump to
   `target + 14`. Calling the trampoline runs the original function
   unchanged.
4. The target's first 14 bytes are overwritten with
   `jmp *0(%rip); .quad clsel_detour`. This clobbers no registers.

The expected prologue is the one GCC 11 emits at `-O2
-fno-omit-frame-pointer` with CET enabled:

```
f3 0f 1e fa        endbr64
55                 push   %rbp
48 89 e5           mov    %rsp,%rbp
41 57              push   %r15
41 56              push   %r14
41 55              push   %r13
```

These are six whole instructions with no RIP-relative operands, so they
can be copied as they are. For another compiler or set of flags, check
the bytes with `objdump -d --start-address=<addr>` and adjust
`expected_prologue`. Any instruction that addresses relative to `%rip`
must not be copied unchanged.

Loaded through `shared_preload_libraries`, the module patches the
postmaster once, and every backend inherits the patched code through
`fork()`. Loaded with `LOAD`, it patches only the current backend and any
parallel workers that backend starts, since workers restore the leader's
libraries.

## Settings

| GUC | Default | Meaning |
|---|---|---|
| `clsel_detour.notice` | `off` | NOTICE for each clause list with at least two clauses that each reference two relations, both lists joining the same pair of relations |
| `clsel_detour.force_sel` | `-1` | If `>= 0`, return this selectivity for such lists |

`force_sel` exists to show that one detour reaches both estimates that
matter: rows per probe of a parameterized scan (`varRelid != 0`) and
the join size (`varRelid = 0`).

## Build and try

```bash
make PG_CONFIG=/path/to/pg_config
sudo make PG_CONFIG=/path/to/pg_config install
psql -f sql/example.sql      # on a throwaway cluster
```

Results on PostgreSQL 18, x86-64:

| | Index Scan rows | Nested Loop rows |
|---|---|---|
| core estimate | 2 | 97 |
| actual | 200 | 10000 |
| `force_sel = 0.001` | 200 | 10000 |

With `notice = on`, a single EXPLAIN of that query reaches the detour
three times with `varRelid = 1` (parameterized size and index costing)
and once with `varRelid = 0` (join size).

## Limitations

- x86-64 Linux only. The prologue pattern is specific to one build.
- A policy that forbids writable code pages (SELinux `execmod`,
  `MemoryDenyWriteExecute=yes`, a hardened kernel) makes `mprotect()`
  fail. The module then reports a WARNING and does nothing.
- Callers that skip `clauselist_selectivity_ext()` are not covered:
  `approx_tuple_count()` multiplies `clause_selectivity()` per clause.
- There is no unpatch. The patch stays in place until the process exits.

## License

MIT
