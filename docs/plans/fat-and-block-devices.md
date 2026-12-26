# FAT, block devices, and storage without a page cache

A study of the FAT code as it is on 2026-12-25, asked by the owner, and the
direction he set for it the same day. Nothing here is implemented yet, and
the design part is a first cut to be discussed one topic at a time.

**Status:** study done. The defects that needed no new design were fixed on
2026-12-25, in twenty commits from `ad9fbc3ec` to `613e157fe`: see "What was
fixed". The design part is not started.

## The short version

- **The FAT code works for one case only:** an image that our own build
  made with mtools, entirely in memory, read-only. Outside that case it has
  real defects. Two were confirmed by a run: a file with a non-ASCII name
  is reachable only under a mangled short name, and a FAT16 root directory
  shows only its first 128 slots (42 files of 150 in the test).
- **It trusts the image completely.** No field of the header and no cluster
  number is checked. A damaged or hostile image gives a division by zero at
  mount, reads outside the image, an endless loop, or an overflow of a
  buffer in the kernel. Today the image is ours, so this is latent; it stops
  being so the day a real disk is mounted.
- **Its shape cannot grow into what is wanted.** Every function computes a
  pointer into the image (`(u8 *)hdr + sector * size`). Writing, a real
  device, and a build without a page cache all need the same change first:
  the filesystem asks somebody else for its blocks.
- **The direction** (owner, 2026-12-25): FAT16/32 with create and write,
  tested on Linux through a tool of our own; block devices in memory that
  can be created, partitioned, formatted and mounted from Tilck; later a
  real disk; and no hard dependency on a page cache, because Tilck is to
  scale down to CPUs with no MMU.

## What exists

| Piece | File | Lines |
|---|---|---|
| The on-disk format and the directory walk, shared with the bootloaders | `common/fat32_base.c`, `include/tilck/common/fat32_base.h` | 923 + 319 |
| The kernel's filesystem driver | `kernel/fs/fat32.c` | 633 |
| `mmap()` of a file: the pages of the RAM disk are mapped as they are | `kernel/fs/fat32_mm.c` | 206 |
| The build tool that compacts and aligns an image | `scripts/build_apps/fathack.c` | 273 |
| Unit tests | `tests/unit/fat32_test.cpp`, `fat_io_test.cpp`, `fat_mmap_test.cpp` | 3 + 2 + 4 tests |

The images are made by mtools (`mformat`, `mlabel`, `mmd`, `mcopy`), with
one copy of the FAT, then compacted and aligned by `fathack`. Both
bootloaders use the shared file to find how much of the RAM disk is in use
and to load the kernel.

One thing in it is worth keeping as an idea: `mmap()` maps the image's own
pages into the process, with no copy and no cache. That is "execute in
place", and it is exactly how a system without a page cache can still map
files, when the device is memory.

## The defects

"Run" means reproduced on 2026-12-25 with the unit tests' build of the
library, on images made with mtools; "read" means found by reading and not
tried.

### Names

| # | Defect | How known |
|---|---|---|
| N1 | **A long name with a non-ASCII character is dropped,** and the file appears under its short name. `caffè_latte.txt` is listed as `CAFF\xd4_~1.TXT`, with a raw byte of the DOS code page in it (not valid UTF-8); `日本語.txt` as `___.TXT`. Nothing is refused and nothing is said. | run |
| N2 | **The long-name buffer can overflow.** The parts of a long name are appended with no limit: 20 full parts under one checksum, which no legal name has, already write past a 256-byte buffer in a structure on the kernel stack. | read |
| N3 | **Deleted long-name parts are not skipped.** They are taken before the check for a deleted entry, so the name of a deleted file can end up joined to, or given to, the file that follows, when the checksums match. Not reproduced with mtools, which reuses the slots. | read |
| N4 | The order numbers of the parts are ignored; only the checksum ties them together. | read |
| N5 | A short name that begins with 0x05 (which stands for 0xE5) is shown wrong; one with a space inside is cut. | read |
| N6 | **A name of 255 characters is listed with a length of 0:** the length field of a directory entry of the VFS is one byte and includes the terminator. | read |
| N7 | A path that goes through a file (`file/x`) fails with ENOENT, not ENOTDIR. | read |

### Directories

| # | Defect | How known |
|---|---|---|
| D1 | **A FAT16 root directory is cut at one cluster.** It has a fixed size of its own (512 slots as mtools makes it), but only one cluster of slots is read: 128 with our 4 KB clusters. Of 150 files, 42 were listed and `file_number_100.txt` was not found. Since the forced FAT32 went away (D-131) our own RAM disk can be FAT16. | run |
| D2 | **The root directory has no identity of its own:** it is "the pointer to its first slot", which normally holds the volume label. On a volume with no label that slot is a file: the file and the root are then the same object, and the root is no longer a directory for `stat()` and `getdents()`. | read |
| D3 | **A directory has several identities:** its entry in the parent, its own `.` and the `..` of each child are three different "inodes", with three inode numbers. | read |
| D4 | Listing a directory walks it from the start at every call. | read |

### Trust in the image

| # | Defect | How known |
|---|---|---|
| T1 | **Nothing of the header is checked at mount:** a sector size or a cluster size of 0 divides by zero; a total smaller than the metadata gives a huge count of clusters; FAT12 reaches assertions; the size of the RAM disk is not compared with the size the header claims. | read |
| T2 | **No cluster number is checked.** A value of 0, 1, or beyond the last cluster becomes a pointer outside the image: the kernel reads, and with `mmap()` maps to a process, memory that is not the file's. | read |
| T3 | **A chain that loops is followed for ever,** in a read, a seek, a walk or a map. | read |
| T4 | What the image may legally contain is asserted: a bad-cluster mark, a file whose size is longer than its chain. A debug kernel panics; a release one goes on with the bad value. | read |

### What a program sees

| # | Defect | How known |
|---|---|---|
| S1 | `pread()` fails with EPERM (in the review as F-D2): the position of a file is a cluster kept in the handle. | read |
| S2 | **Times are wrong:** the seconds are stored in units of two and read as units of one; the hundredths are divided by ten. | read |
| S3 | Every file is `0777`, the read-only attribute is ignored, the block count is not rounded up. | read |
| S4 | A mapping shows, after the end of the file, what the cluster holds (in the review as D-125). | known |

### The tools of the build and the boot

| # | Defect | How known |
|---|---|---|
| B1 | **Compaction leaves `.` and `..` pointing to the old clusters** of the directories it moves. Tilck does not read them; another system would. | read |
| B2 | The loops over the clusters stop two short, so the used size is computed wrong when the last two clusters are in use; one of them has no bound at all on a full volume. | read |
| B3 | Only the first copy of the FAT is written, and for FAT32 the summary sector and the backup header are not kept up to date. Our images have one copy. | read |

## What was fixed

Every fix has a unit test that failed before it, most of them in
`tests/unit/fat_image_test.cpp`, on images made by mtools at build time or
damaged in memory by the test.

| Defect | Result |
|---|---|
| T1 | The header is checked once, by one function of the shared file, before anything else is used. A bad one fails the mount with a message. |
| T2, T3, T4 | No cluster number is used without a check, and a chain cannot be longer than the volume: directories, lookups, reads, seeks, `mmap()`, the compaction. The kernel returns EIO. |
| N1 | Long names are converted to UTF-8. `caffè_latte.txt` and `日本語.txt` are listed and found by those names. A space or a `!` also made a long name invalid, which the study had missed: fixed. Short names with bytes above 127 are read with code page 437, as Linux does by default (a table of 16 lines). |
| N2, N3, N4 | A long name is put together as the specification says: parts in descending order from the one marked as last, one checksum, nothing from a deleted entry, 255 characters at most. |
| N5, N7 | Fixed. For N7 only the function of the bootloaders was wrong: programs already got ENOTDIR from the VFS. |
| N6 | The length of a name in a directory entry of the VFS is now 16 bits. |
| D1 | All the root directory of a FAT16 volume is read. Before, 7 of 153 entries were listed on the test image. |
| D2 | The root directory has an entry of its own, kept with the volume. |
| D3 | A directory has one inode number. The VFS still identifies a directory by a pointer, so a mount on `/initrd/a` is not seen through `/initrd/a/.` (by reading): left for the design work. |
| D4 | Left for the design work. |
| S1 | `pread()` works. |
| S2, S3 | The times are right; a read-only file has no write bits; the blocks are counted by cluster. |
| S4 | Left for the design work. |
| B1 | The compaction updates `.` and `..`. It mattered more than the study said: the kernel does follow `..`, and after a move a path through it was not found. |
| B2 | The last two clusters count. On the test image, 1.3 MB were reported in use where 36.7 MB were. |
| B3 | The other copies of the FAT follow the first. Not done: the summary sector of FAT32 and the backup header. |

Checked on the final commit: the suites on i386 (debug and two release
builds) and riscv64, in both boot modes; the interactive tests; the boot
time of a release build, 0.108 s before and after.

Left open by this work, and fixed in a second round (`fa2131346` to
`eeb4363b0`):

- **The legacy bootloader had a limit of 64 KB that nothing checked.** The
  build now fails when a stage does not fit. It had 656 bytes left in a
  debug build (64880 of 65536); since `395f28fe3` its file has no symbol table
  and takes 54660 bytes, with 10876 free. The limit is the place where the
  boot partition begins (`MAX_BOOTLOADER_BIN_SZ_KB`).
- The bootloader loaded the kernel file over the boot partition on a
  machine with very little memory (`07127763a`).
- The compaction moves the root directory of a FAT32 volume; only a `..`
  can lead to the root; an entry with a bad short name is not shown;
  `getdents()` reports the errors about its buffer; the copy of the header
  of a FAT32 follows the header; the FAT in use is the one that the header
  says; the root lists `.` and `..`.

Still open:

- **A lookup in a damaged directory gives ENOENT, not EIO:** the function
  of a filesystem that looks a name up cannot return an error to the VFS.
- **A failed mount of the initrd is still a panic** in `main.c`; the line
  before it says why.
- The summary sector of FAT32 is not written (its count stays right; the
  other field is a hint). The root of devfs lists no `.` and `..`.

## The limits that are design, not defects

- The whole volume must be in memory, as one piece.
- Read-only: every write path is `NOT_IMPLEMENTED()`, the locks included.
- A file is identified by the address of its directory entry. That cannot
  survive a rename, nor the move of an entry.
- No FAT12. Names are compared exactly when long, without case when short.
- Little-endian hosts only, and the image must be aligned in memory.

## The direction

Set by the owner on 2026-12-25:

- **FAT write support:** create files and directories. The initrd stays
  read-only; the generic code writes.
- **A tool of our own** that does what mtools does, built on the same
  library, so that all of it is tested on Linux by unit tests.
- **Block devices in memory first:** create and destroy them at run time,
  partition and format them from Tilck, mount them. "Full support for
  in-memory block devices is a key feature for testing."
- **Then a real disk** (virtio-blk is a candidate): FAT16/32 on it is
  Tilck's first filesystem that is not in memory.
- **No hard dependency on the page cache:** "the filesystems should use an
  interface for IO that could bypass the page cache entirely for certain
  block devices or for a build that doesn't support that at all."
- **Tilck is to scale down to CPUs without an MMU** (the Cortex-R kind, a
  few MB of RAM), and up to the Cortex-A kind with a few GB. With no virtual
  memory there is no memory mapping; a filesystem there has its block equal
  to the device's block and always does direct I/O. The CPUs with an MMU are
  the first class for now, but the design must not assume virtual memory
  where it does not have to.

## A first shape, to be discussed

One idea carries most of it: **a filesystem never computes where a block
is. It asks its device for the block, uses it, and gives it back.**

Who answers decides everything else, and the filesystem does not know:

| The device | What "give me block N" returns | Cost |
|---|---|---|
| Memory (the RAM disk, a block device in memory) | a pointer into the device's own memory | none: no copy, no cache |
| A real disk, no cache (a small or no-MMU build, or a device marked so) | one of a few buffers that the mount reserved, filled by a read | one read per block; nothing is allocated after the mount |
| A real disk with the page cache | the page of the cache | as the cache decides |

- For FAT the block is the sector or the cluster of the volume, so on a
  device with the same block size no data is ever copied twice.
- `mmap()` becomes a property of the first and the third row. On the second
  it is refused. That is the no-MMU case, and also what a hard real-time
  process is allowed to use.
- The bootloaders keep working: they are the first row.
- Writing needs two more things from the device: "this block changed" and
  "write it now".

Three more pieces follow from the direction:

- **Names.** Convert between the UTF-16 of the disk and UTF-8, in both
  directions, with a small function and no table. Checking every name at
  mount would cost a walk of the whole volume at boot, which the boot-time
  rule forbids; converting costs nothing at mount and makes every name
  valid. What is left to decide is the short names with bytes of a DOS code
  page.
- **Our own tool.** A host program on top of the library: format, list,
  copy in and out, make directories, remove, check. It replaces mtools in
  the tests first, and `fathack` can become one of its commands. The same
  program built for Tilck is the formatter there, with no port of anything.
- **Partitioning on Tilck.** BusyBox, which we ship, has `fdisk` (3240
  lines, off in our configuration). It needs a block device node with
  read, write and seek, and four requests: the size of the device, its
  sector size, a geometry (any), and "read the partition table again".
  Turning it on changes `other/busybox.config`, so it needs the same
  rebuild of the toolchain as job control. BusyBox's `mkfs.vfat` makes
  FAT32 only, which is one more reason to format with our own tool. The
  `fdisk` of util-linux needs four libraries and is not worth it. A
  partition table is 64 bytes: if BusyBox's does not fit, a command of our
  tool does.

## A possible order

1. **A round on the defects that need no new design.** Done on 2026-12-25.
2. **The block access** above, with the memory device only, and the FAT
   code moved onto it. No change in behaviour; the unit tests are the
   proof.
3. **Identity:** a directory is its first cluster, a file is its entry's
   place. This is where FAT meets P3 of the review (the inode owned by the
   VFS).
4. **Writing in the library, and the tool,** tested on Linux only.
5. **Block devices in memory in the kernel,** the device nodes, mounting.
6. **Writing in the kernel,** which needs the locking of P4.
7. **A real disk.**

Steps 2 to 4 do not depend on P2 to P5 and can go before or beside them.
Steps 5 to 7 are the block layer and the mounting that the review already
plans; this file gives them their first user.

## Open

- The shape of the block access: the first design topic, when the owner
  opens it.
- What a no-MMU build means for the rest of the kernel is not studied here:
  only that the storage path must not be what prevents it.
