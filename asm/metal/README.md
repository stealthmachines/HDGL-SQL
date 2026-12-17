# HDGL-SQL on bare metal (hdgl_router64)

The metal build of `asm/hdgl_store.asm` runs inside
[hdgl_router64](https://github.com/stealthmachines/hdgl_router64) v0.4 and keeps the
database in disk sectors. `hdgl_router64-v0.4-sql.patch` is everything the router
needs; it touches `src/hdgl_router64.asm` and `build.sh` only.

## Build

```bash
git clone -b v0.4 https://github.com/stealthmachines/hdgl_router64
cd hdgl_router64
patch -p1 < /path/to/HDGL-SQL/asm/metal/hdgl_router64-v0.4-sql.patch
cp /path/to/HDGL-SQL/asm/hdgl_store.asm /path/to/HDGL-SQL/asm/hdgl_sql.asm src/
bash build.sh        # step [4b] builds bin/hdgl_store.bin and puts it at sector 2048
```

## Run

```bash
qemu-system-x86_64 -drive file=bin/hdgl_router64.img,format=raw,if=ide \
    -boot order=c -m 128M -serial stdio -no-reboot -display none
```

```
Router64> sql open my-secret
store: every statement signed and matching. statements 0
Router64> sql CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER DEFAULT 7)
ok
Router64> sql INSERT INTO users VALUES (1, 'ann', 30), (2, 'bob', NULL)
ok
Router64> sql SELECT * FROM users
1|ann|30
2|bob|
Router64> sql close
```

Also `sql put <key> <type> <json>`, `sql get <key>`, `sql del <key>`, `sql begin`, `sql end`.

## What the patch adds to the router

- **Seam 1:** `.disk_write` (ATA PIO WRITE SECTORS, one sector a command, waits for the
  drive after each) and `.disk_flush` (FLUSH CACHE), next to `.disk_read`.
- **`sql` command:** on first use it fills a small vector at 0xEFF000
  (`com1_send`, `disk_read`, `disk_write`, `disk_flush`), reads the module from sector 2048
  (its first sector says how many follow) to 0xF00000 and jumps in. The module answers
  `eax = 1` like every other shell command.
- Shell line 64 → 256 bytes (SQL lines are long).

## Disk layout (512-byte sectors)

| LBA | What |
|-----|------|
| 2048 + | the module (`hdgl_store.bin`, ~26 KB) |
| 4096 | the sign log's length (`HDGLSLOG`, u64), written after each record |
| 4104 + s × 8192 | strand s, 4 MiB each, 8 strands |
| 69640 + | `signs.hdgl`, 4 MiB: one 20-byte sign per statement (version 3) |

Memory: the store state at 0x1000000, its arena from 0x1010000 up to 0x3E00000.
`sql open` turns on SSE (the module copies with it). Time comes from the CMOS clock.

## Reading a metal database with the C build

```bash
make metal-extract
./hdgl_metal_extract bin/hdgl_router64.img ./from_metal
./hdglsql -key my-secret ./from_metal
```

Every statement's sign is checked exactly as for the C build's own files. A disk written by an earlier module (one seal, or version-1/2 signs) is refused by this one (nothing is cut); `hdgl_metal_extract` does not read it either.

## Limits, plainly

- One ATA channel (the boot disk the router found), LBA28, PIO: slow, but every
  statement is on the medium (flushed) before `ok` is printed.
- 8 strands of 4 MiB. A strand that would pass 4 MiB refuses the write.
- No free(): memory comes from one arena until `sql close`.
- The SQL subset of `asm/hdgl_sql.asm` (see the main README).
