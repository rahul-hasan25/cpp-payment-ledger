# Mini Payment & Tamper-Evident Audit Ledger Engine (`cpp-payment-ledger`)

![C++17](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus&logoColor=white)
![CMake](https://img.shields.io/badge/CMake-3.16%2B-064F8C?logo=cmake&logoColor=white)
![SQLite WAL](https://img.shields.io/badge/SQLite-3.55.0%20WAL-003B57?logo=sqlite&logoColor=white)
![Platform](https://img.shields.io/badge/Sockets-Winsock2%20%2F%20POSIX-4A5568)
![Dependencies](https://img.shields.io/badge/External%20Dependencies-Zero-2E7D32)

A zero-dependency C++17 payment ledger engine combining **atomic double-spend-safe transfers**, a **FIPS 180-4 SHA-256 hash-chained audit log**, **rule-based AML/compliance flagging**, and a **multi-threaded cross-platform TCP server** backed by embedded SQLite (`WAL` mode, `synchronous = FULL`).

Built cleanly from scratch without Boost, OpenSSL, or external test frameworks — compiles offline with strict warnings-as-errors (`-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-maybe-uninitialized -Werror` on GCC, `/W4 /permissive- /WX` on MSVC). *(`-Wno-maybe-uninitialized` avoids GCC `-O2`/`-O3` false positives inside `libstdc++` `std::variant` storage; `-Wuninitialized` stays enabled.)*

---

## Why This Project Matters (Engineering Highlights)

| Domain | Implemented Mechanism |
| :--- | :--- |
| **Digital Banking / Payment Engines** | Stores money strictly as `int64_t` minor units (no floating-point rounding bugs). Enforces positive amounts, no self-transfers, `INT64_MAX - amount` overflow checks, and `OPENING` ledger rows so `sum(balances)` reconciles cleanly with transactions. |
| **Concurrency & Zero Deadlocks** | Fixed 64-stripe `FNV-1a` account locks acquired via collision-safe `std::scoped_lock` (locks once on hash collision, ascending index otherwise), layered strictly above `writer_mutex_` and SQLite `BEGIN IMMEDIATE` transactions. |
| **Tamper-Evident Audit Ledger** | Hand-rolled, endian-safe, zero-UB FIPS 180-4 SHA-256 chaining every transaction to `prev_hash` (`GENESIS` for row 1) over a versioned, length-prefixed `v1` preimage. Streaming `O(1)`-memory `VERIFY_LEDGER` pinpoints the exact corrupted `tx_id` (`GENESIS_MISMATCH`, `PREV_HASH_MISMATCH`, `HASH_MISMATCH`). |
| **KYC / AML Compliance** | Extensible `IComplianceRule` engine evaluates configurable high-amount (`> threshold`) and 60-second sliding-window velocity (`>= max_tx` prior outbound transfers) rules **inside** the write transaction so rolled-back transfers never pollute velocity counts. |
| **High-Reliability Networked Systems** | Custom C++17 `ThreadPool`, RAII move-only Winsock2/POSIX sockets (`SO_EXCLUSIVEADDRUSE` on Win32), incremental TCP `LineReader` framing (partial/coalesced reads, `\r\n`, 4096-byte cap, NUL rejection), strict `std::from_chars` parser, parameterized prepared statements only, and race-free graceful shutdown. |

---

## Architecture Overview

Dependencies are strictly acyclic and point downward toward explicit interfaces (`ILedgerRepository`, `IWriteSession`, `IComplianceRule`):

```mermaid
graph TD
    Main["src/main.cpp (Server CLI & Signals)"] --> Net["net/ (TcpServer, ThreadPool, LineReader, Socket)"]
    Main --> Proto["protocol/ (Parser, Formatter, Dispatcher)"]
    Main --> Engine["engine/ (LedgerEngine)"]
    Main --> Storage["storage/ (SqliteLedgerRepository)"]
    Client["client/client_main.cpp"] --> Net
    Tests["tests/test_ledger.cpp (19 Suites)"] --> Engine
    Tests --> Proto
    Tests --> Crypto["crypto/ (SHA-256, HashChain)"]
    Tests --> Storage
    Tests --> Net

    Net --> Proto
    Proto --> Engine
    Engine --> RepoIf["storage/ILedgerRepository"]
    Engine --> AmlIf["aml/IComplianceRule"]
    Engine --> Crypto
    Storage --> RepoIf
    Storage --> SQLite["third_party/sqlite3 (Static C Lib, 3.55.0)"]
```

### Lock Hierarchy (Deadlock-Free DAG)

```text
Level 0: ThreadPool::queue_mutex_          [Never held during task execution or nested below]
Level 0: TcpServer::active_clients_mutex_  [Leaf lock; workers unregister before closing sockets]
         ─── no edges to Levels 1–3 ───
Level 1: account_stripes_[0..63]           [FNV-1a(account_id) % 64; ascending order, collision-safe]
Level 2: LedgerEngine::writer_mutex_       [Serializes dedicated SQLite writer + hash-chain append]
Level 3: SQLite BEGIN IMMEDIATE lock       [WAL + synchronous=FULL + busy_timeout=5000ms]
Leaf:    ReadConnectionPool mutex          [Pop/push query_only reader handle only; never held during SQL]
```

> **Storage Note:** File-backed databases use 1 dedicated writer connection plus a pool of `query_only` WAL readers (declared so readers close before the writer checkpoints WAL). `:memory:` databases automatically fall back to a single serialized connection.

---

## Quickstart

### Prerequisites
- CMake `>= 3.16`, Ninja (or Visual Studio / Make), and a C++17 compiler (`GCC >= 9`, `Clang`, or `MSVC 2019+`).
- No external libraries to install — SQLite `3.55.0` amalgamation is bundled in `third_party/`.

### Windows (PowerShell + MinGW-w64 / WinLibs)

```powershell
# Configure & build (Release)
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-release

# If an older compiler (e.g., C:\MinGW\bin GCC 6.3.0) appears earlier on Machine PATH,
# pass the MinGW-w64 compiler paths explicitly:
# cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release `
#   -DCMAKE_C_COMPILER="C:/path/to/mingw64/bin/gcc.exe" `
#   -DCMAKE_CXX_COMPILER="C:/path/to/mingw64/bin/g++.exe"

# Run automated test suite
ctest --test-dir build-release --output-on-failure --verbose

# Start server (default 127.0.0.1:9090, ledger.db)
.\build-release\ledger_server.exe --port 9090 --db ledger.db --aml-threshold 100000 --aml-max-tx 5 --aml-window-sec 60

# In a second terminal, start interactive CLI client
.\build-release\ledger_client.exe --host 127.0.0.1 --port 9090
```

### Linux / macOS

```bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release
ctest --test-dir build-release --output-on-failure
./build-release/ledger_server --port 9090 --db ledger.db
```

---

## Live Demo Transcript (AML Flagging + Tamper Detection)

Captured directly against `ledger_server.exe` started with `--aml-threshold 500 --aml-max-tx 3 --aml-window-sec 60`:

```text
ledger> PING
OK PING PONG
ledger> CREATE_ACC alice 5000
OK CREATE_ACC account=alice balance=5000 opening_tx=1
ledger> CREATE_ACC bob 0
OK CREATE_ACC account=bob balance=0 opening_tx=NONE
ledger> TRANSFER alice bob 200
OK TRANSFER tx_id=2 from=alice to=bob amount=200 from_balance=4800 to_balance=200 status=CLEARED reason=NONE hash=172e4db4c5276e7a564498838c2bfe4c095b3cf5a71134e4de6d34361eca705c
ledger> TRANSFER alice bob 600
OK TRANSFER tx_id=3 from=alice to=bob amount=600 from_balance=4200 to_balance=800 status=FLAGGED reason=HIGH_AMOUNT hash=3c75bafed3ab50f67bddbf44397db9a840063622d3376decde39781504dc8b96
ledger> TRANSFER alice bob 100
OK TRANSFER tx_id=4 from=alice to=bob amount=100 from_balance=4100 to_balance=900 status=CLEARED reason=NONE hash=658a686ad97ebb87fb758fede5c926b00f6b2729b308d77fe05f67dc632cea49
ledger> TRANSFER alice bob 100
OK TRANSFER tx_id=5 from=alice to=bob amount=100 from_balance=4000 to_balance=1000 status=FLAGGED reason=HIGH_VELOCITY hash=7cc8357a2c63354dd6dedb753f450054026a0987214e43440c4eba5456fdae94
ledger> BALANCE alice
OK BALANCE account=alice balance=4000
ledger> FLAGS 10
OK FLAGS count=2
TX id=5 type=TRANSFER from=alice to=bob amount=100 status=FLAGGED reason=HIGH_VELOCITY ts=1798141638753 hash=7cc8357a2c63354dd6dedb753f450054026a0987214e43440c4eba5456fdae94
TX id=3 type=TRANSFER from=alice to=bob amount=600 status=FLAGGED reason=HIGH_AMOUNT ts=1798141638747 hash=3c75bafed3ab50f67bddbf44397db9a840063622d3376decde39781504dc8b96
END
ledger> HISTORY alice 5
OK HISTORY account=alice count=5
TX id=5 type=TRANSFER from=alice to=bob amount=100 status=FLAGGED reason=HIGH_VELOCITY ts=1798141638753 hash=7cc8357a2c63354dd6dedb753f450054026a0987214e43440c4eba5456fdae94
TX id=4 type=TRANSFER from=alice to=bob amount=100 status=CLEARED reason=NONE ts=1798141638751 hash=658a686ad97ebb87fb758fede5c926b00f6b2729b308d77fe05f67dc632cea49
TX id=3 type=TRANSFER from=alice to=bob amount=600 status=FLAGGED reason=HIGH_AMOUNT ts=1798141638747 hash=3c75bafed3ab50f67bddbf44397db9a840063622d3376decde39781504dc8b96
TX id=2 type=TRANSFER from=alice to=bob amount=200 status=CLEARED reason=NONE ts=1798141638742 hash=172e4db4c5276e7a564498838c2bfe4c095b3cf5a71134e4de6d34361eca705c
TX id=1 type=OPENING from=NONE to=alice amount=5000 status=CLEARED reason=NONE ts=1798141638734 hash=f29399704b2d70c29186ad1f935bc48a73bc6d5d860c834512dbc70b2f0386f1
END
ledger> VERIFY_LEDGER
OK VERIFY_LEDGER VALID count=5 head=7cc8357a2c63354dd6dedb753f450054026a0987214e43440c4eba5456fdae94
--- [External attacker modifies SQLite directly: amount_minor=9999 on tx id=2] ---
ledger> VERIFY_LEDGER
OK VERIFY_LEDGER TAMPERED tx_id=2 reason=HASH_MISMATCH checked=2 expected=980c60fdabf13cc54ecad6d5d946c71ab7276ec31febc863e9d75c0cf0e94091 actual=172e4db4c5276e7a564498838c2bfe4c095b3cf5a71134e4de6d34361eca705c
ledger> QUIT
OK QUIT BYE
```

---

## Wire Protocol Reference

Line-based ASCII/UTF-8 protocol terminated by `\n` (trailing `\r` stripped, max `4096` bytes). Verbs are case-insensitive; `account_id` is strictly case-sensitive and matches `^[A-Za-z0-9_-]{1,32}$`. Amounts are strict decimal digits (`0-9` only, no sign or decimals).

| Command | Request | Success Response |
| :--- | :--- | :--- |
| `PING` | `PING` | `OK PING PONG` |
| `CREATE_ACC` | `CREATE_ACC <account_id> [initial_balance_minor]` | `OK CREATE_ACC account=<id> balance=<int64> opening_tx=<id\|NONE>` |
| `BALANCE` | `BALANCE <account_id>` | `OK BALANCE account=<id> balance=<int64>` |
| `TRANSFER` | `TRANSFER <from> <to> <amount_minor>` | `OK TRANSFER tx_id=<id> from=<from> to=<to> amount=<int64> from_balance=<int64> to_balance=<int64> status=<CLEARED\|FLAGGED> reason=<reason\|NONE> hash=<hex64>` |
| `HISTORY` | `HISTORY <account_id> [limit]` *(1..500, default 50)* | `OK HISTORY account=<id> count=<N>` → `N` `TX ...` lines → `END` |
| `VERIFY_LEDGER` | `VERIFY_LEDGER` | `OK VERIFY_LEDGER VALID count=<N> head=<hex64\|GENESIS>` or `OK VERIFY_LEDGER TAMPERED tx_id=<id> reason=<CODE> checked=<K> expected=<hex64\|GENESIS> actual=<hex64>` |
| `FLAGS` | `FLAGS [limit]` *(1..500, default 50)* | `OK FLAGS count=<N>` → `N` `TX ...` lines → `END` |
| `QUIT` | `QUIT` | `OK QUIT BYE` *(closes client session)* |

All errors return a single sanitized line `ERR <CODE> <message>` (`EMPTY_COMMAND`, `UNKNOWN_COMMAND`, `INVALID_SYNTAX`, `INVALID_REQUEST`, `LINE_TOO_LONG`, `INVALID_ACCOUNT_ID`, `INVALID_AMOUNT`, `INVALID_LIMIT`, `SELF_TRANSFER`, `ACCOUNT_EXISTS`, `ACCOUNT_NOT_FOUND`, `INSUFFICIENT_FUNDS`, `AMOUNT_OVERFLOW`, `SERVER_BUSY`, `DB_BUSY`, `INTERNAL_ERROR`). Internal SQLite error strings are never leaked to clients.

---

## Verification Summary

All **19 automated test suites** in `tests/test_ledger.cpp` compile with **zero warnings** under `-Werror` in both Debug and Release (`-O3`), and pass via `ctest` (`1.66 s` Debug, `1.24 s` Release on WinLibs GCC 16.2.0):

- **Storage & Schema (6):** WAL & `STRICT` type enforcement + 4 partial covering indexes, account CRUD, `SqliteTx` / `IWriteSession` auto-rollback, `CHECK` + foreign-key enforcement, `HISTORY`/`FLAGS`/ordered streaming scan, `:memory:` fallback.
- **Cryptography (4):** FIPS 180-4 SHA-256 vectors (`""`, `"abc"`, 55/56/63/64/65/119/128-byte boundaries, 1M `'a'` bytes), incremental chunked == one-shot + post-`final()` reuse, length-prefixed `v1` canonical ambiguity resistance (`("ab","c") != ("a","bc")`), constant-time lowercase hex comparison.
- **Engine, Concurrency & AML (5):** boundary validation & `INT64_MAX` overflow, **10-thread double-spend stress test** (C++17 `mutex`+`condition_variable` barrier → exact 5 OK / 5 `INSUFFICIENT_FUNDS`, final balance `0`, valid chain), **8-thread bidirectional deadlock stress test** (forcing deliberate FNV-1a stripe collisions), 4 raw-SQLite tamper cases (amount edit, status edit, middle delete, genesis delete), deterministic fake-clock AML threshold/sliding-window/expiry/combined-flag/rollback tests.
- **Protocol & Networking (4):** full parser/edge-case matrix, exact wire output & CR/LF error sanitization, `LineReader` framing (1-byte reads, coalesced packets, CRLF, 4096-byte boundary, embedded `\0`), end-to-end loopback TCP server test with concurrent clients, oversize rejection, and graceful shutdown.

### Winsock2 Shutdown Lesson Learned
During Phase 5 testing on Windows, `shutdown(SD_BOTH)` sent a TCP FIN to the peer without immediately unblocking a worker's blocking `recv()` while the peer stayed open — causing `server.stop()` to wait for the 5-second `SO_RCVTIMEO`. Updating `TcpServer::handle_client()` to poll in short `wait_readable()` slices (≤ 200 ms) while tracking idle elapsed time and checking `stop_requested_` made shutdown deterministic and sub-second on both Winsock2 and POSIX (dropping total CTest time from `6.24 s` to `1.66 s` in Debug).

---

## Security Model & Known Limitations

| Area | Status in v1 |
| :--- | :--- |
| SQL injection | **Mitigated** — exclusively parameterized `sqlite3_prepare_v2` + `sqlite3_bind_*` queries (`SQLITE_DQS=0`, `trusted_schema = OFF`). |
| Double-spending & deadlocks | **Mitigated** — collision-safe striped `std::scoped_lock` + `writer_mutex_` + SQLite `BEGIN IMMEDIATE`. |
| Floating-point rounding & integer overflow | **Mitigated** — `int64_t` minor units, strict `std::from_chars`, `INT64_MAX - amount` guard. |
| Row tampering, middle deletes, genesis deletes | **Mitigated** — length-prefixed `v1` SHA-256 chain covering every immutable column; `VERIFY_LEDGER` detects exact `tx_id`. |
| Protocol injection / memory DoS | **Mitigated** — 4096-byte line cap, NUL/control/non-ASCII rejection, CR/LF error sanitization, bounded `max_connections`. |
| Transport encryption (TLS / mTLS) | **Out of scope for v1** — binds to `127.0.0.1` by default; place behind a TLS terminator or add OpenSSL/Schannel for network deployment. |
| Authentication & Authorization | **Out of scope for v1** — clients can access any account; no remote `SHUTDOWN` command is exposed. |
| Tail truncation of the latest row | **Known limitation** — a purely local hash chain cannot detect deletion of the final row without an external signed checkpoint/anchor. |
| High-concurrency idle connections | **Known limitation** — one worker thread per connected client; v2 upgrade path is `WSAPoll`/`epoll`/IOCP framing feeding completed lines into `ThreadPool`. |
| Single currency & idempotency keys | **Out of scope for v1** — single-currency minor units; optional `idempotency_key` on `TRANSFER` is planned for v2. |

---

## License & Third-Party Credits
- Embedded SQLite amalgamation (`third_party/sqlite3.c`, `third_party/sqlite3.h`, version `3.55.0`) is in the **public domain** ([sqlite.org](https://www.sqlite.org/)).
