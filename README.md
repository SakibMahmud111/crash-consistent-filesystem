# Crash-Consistent Metadata Journaling Layer for VSFS

> A low-level C systems programming implementation of a multi-transaction Redo Journaling system to ensure metadata integrity and crash-consistency in a custom VSFS-like file system.

[![C Language](https://img.shields.io/badge/Language-C99-00599C.svg?style=flat&logo=c&logoColor=white)](https://en.wikipedia.org/wiki/C_(programming_language))
[![Operating Systems](https://img.shields.io/badge/Domain-Operating%20Systems-purple.svg?style=flat)]()
[![File Systems](https://img.shields.io/badge/Storage-Block%20Storage%20%26%20Filesystems-orange.svg?style=flat)]()

---

## 📌 1. About the Project

This systems-level project designs and implements a **Redo Journaling Layer** inside `journal.c` to handle structural state updates safely within a custom Very Simple File System (VSFS) disk image. 

The primary focus is to bypass the classic "Crash Consistency Problem" where unexpected power cuts or software crashes middle-operation leave an on-disk filesystem corrupt, mismatched, or broken. By forcing all changes into a write-ahead logging boundary first, the system guarantees strict atomicity and durability for block operations.

### 💾 VSFS-Like Disk Architecture Layout
The target file system consists of a static layout stretching across **85 individual 4KB block regions**:
* **Superblock:** 1 Block (Tracks absolute geometries, offsets, and magic numbers)
* **Journal Log Space:** 16 Blocks (Dedicated append-only space managed by `journal.c`)
* **Inode Bitmap:** 1 Block (Tracks allocation state of the metadata records)
* **Data Bitmap:** 1 Block (Tracks allocation state of data clusters)
* **Inode Table:** 2 Blocks (Stores explicit metadata attributes like type, link counters, and direct block indexes)
* **Data Blocks:** 64 Blocks (Stores raw data directory elements and payloads)

---

## 💡 2. Problem & Value Proposition

### The Problem
When a file is created or written to, the file system must execute multiple sequential disk modifications: it must flip bits in the bitmaps, register an active entry within the Inode table, and format directory entries inside the data blocks. If a terminal power failure occurs halfway through these transactions, the disk becomes corrupted. The system faces mismatched state invariants—such as a directory entry pointing to an unallocated or unmapped inode slot.

### The Solution
By inserting a transactional **Redo Journal**, this implementation enforces a rigorous **Write-Ahead Logging** protocol. Rather than modifying home blocks on the fly, updates are bundled into individual atomic units containing explicit data modifications coupled with a sealing token. If a system failure happens midway, incomplete transaction records are safely discarded or replayed during boot configurations, effectively establishing total data durability.

### Key Core Features
* **Atomic `create` Logging:** Evaluates current file metadata states in memory, allocates free resources safely, and constructs non-overlapping multi-block record chains appended into the journal alongside an active `COMMIT` record.
* **Crash-Durable `install` Subroutines:** Processes sequentially recorded log transactions, groupings, and metadata payloads, replaying them into actual physical disk home positions only when a valid, well-formed `COMMIT` block sequence exists.
* **Rigorous Structural Verification:** Extensively validated against continuous testing boundaries using custom block check modules (`validator.c`) to verify bitmap parity, name terminations, index limits, and pointer validation.

---

## 📈 3. Deep-Dive Architecture & Record Invariants

The journal is formatted as an append-only stream of records initialized with a custom signature header (`JOURNAL_MAGIC = 0x4A524E4CU`). 

### The Transaction Life Cycle
1. **The Log Phase (`create`):** New records are mapped using specific structural blocks containing a metadata header (`REC_TYPE_DATA`) alongside targeting attributes like destination block IDs.
2. **The Serialization Barrier:** Once all modified structural fragments are captured, a distinct end token record (`REC_TYPE_COMMIT`) is committed to disk. At this stage, your data modifications are officially durable.
3. **The Replay Phase (`install`):** The engine crawls sequentially through the log tracking completed blocks. If a crash isolates a trail of records lacking a final `COMMIT` token, the log tail is completely skipped during the replay sequence, enforcing transaction integrity.

---

## 🚀 4. Getting Started & Implementation Workflow

### Prerequisites
Compilation requires a standard modern C compiler configuration (such as `gcc` or `clang`) on an environment supporting standard block filesystem descriptors:
```bash
gcc -Wall -Wextra -O2 journal.c -o journal

```

### Local Execution Strategy

1. **Re-initialize the Base Image:** Formats and constructs a clean default target disk filesystem (`vsfs.img`):
```bash
./mkfs

```


2. **Log a File Transaction (`create`):** Pre-allocates structures and safely logs a transaction block chain for a given filename without touching home positions:
```bash
./journal create file_test.txt

```


3. **Verify Integrity Prior to Syncing:** The validator tool ensures that home storage tracks remain clean and untouched at this stage:
```bash
./validator

```


4. **Flush and Replay the Log (`install`):** Replays verified committed entries directly into their persistent home block offsets and resets the journal header pointer:
```bash
./journal install

```


5. **Post-Commit Validation Pass:** Run the validator to confirm that all structural blocks match perfectly across the modified bitmaps and inode tables:
```bash
./validator

```



### 📁 Repository Structure

```filepath
├── journal.c        # Principal Journaling Engine (Transactional logic, create, install)
├── mkfs.c           # Target Filesystem Formatter tool codebase
├── validator.c      # Consistency & Sanity checking engine for block validation
├── vsfs.img         # Formatted raw 85-block simulated storage space volume
└── README.md        # Technical project catalog documentation

