# Architecture

VeloxDB is split into focused modules:

- `net`: nonblocking TCP server, acceptor, worker event loops, connection buffers.
- `protocol`: RESP2 parser and response encoder.
- `commands`: command registry and command implementations.
- `storage`: sharded in-memory string engine with TTL metadata.
- `persistence`: append-only file and snapshot helpers.
- `config`, `metrics`, `util`: runtime support.

VeloxDB's standard default TCP port is `7379`. Redis compatibility remains a protocol goal, but
VeloxDB does not bind to Redis's `6379` default unless explicitly configured to do so.

## Networking

The MVP uses a single acceptor loop and multiple worker event loops. Accepted sockets are set
nonblocking and dispatched round-robin to workers. On Linux, the acceptor and workers use `epoll`.
On other platforms, VeloxDB falls back to the portable `poll()` backend. Workers own their client
connections, parser buffers, and write buffers.

The design keeps the event-loop boundary explicit so an `io_uring` backend can be introduced later
without changing command execution or storage interfaces.

## Command Execution

Requests are parsed as RESP arrays and executed through `CommandRegistry`. Command names are
case-insensitive. Unsupported commands return Redis-style errors.

Command execution is currently shared-state concurrent: each command directly accesses the sharded
storage engine. Future work can route single-key commands to owning shards and coordinate multi-key
commands explicitly.

## Storage

`StorageEngine` owns configurable shards. Each shard has its own `std::unordered_map` and
`std::shared_mutex`. Values store:

- owned string bytes
- optional absolute expiry timestamp
- version counter
- last access timestamp

Memory accounting is approximate: each key counts its key and value bytes plus a fixed overhead.

`GET` holds the shard lock in shared mode and refreshes the key's access time atomically, so
readers of the same shard do not block each other.

`MSET` locks every shard it touches in shard order, checks sizes and memory for all keys, and
then writes all of them or none.

## Eviction

`storage.eviction_policy` decides what a write does when it would exceed `storage.max_memory`.
The default, `noeviction`, fails the write with an OOM error. The other policies use Redis's
names and make room by evicting keys first:

| Policy | Evicts |
| --- | --- |
| `allkeys-lru` | the least recently used key |
| `allkeys-random` | a random key |
| `volatile-lru` | the least recently used key that has a TTL |
| `volatile-random` | a random key that has a TTL |
| `volatile-ttl` | the key with a TTL that expires soonest |

Eviction is approximate, like Redis: it starts at a random shard, samples
`storage.eviction_samples` keys there (default 5) and evicts the best candidate. LRU and TTL
policies check every key of a shard that holds 128 keys or fewer. A writer evicts
from its own locked shards directly and only try-locks other shards, so eviction never waits on
another lock. It never evicts the keys the write itself is setting. If no eligible key can be
found, for example under a `volatile-*` policy with no TTL keys, the write fails with OOM.
Evictions are counted in `INFO` as `evicted_keys`.

## Expiration

Expiration happens in two ways:

- Lazy expiration when a key is accessed.
- Active expiration in a background loop that samples bounded work per shard.

This avoids large stop-the-world cleanup passes.

## Persistence

AOF stores write commands as RESP arrays. Startup recovery replays complete commands and ignores a
partial final command. Expiry is persisted with absolute millisecond timestamps (`PXAT`/`PEXPIREAT`)
to avoid relative-TTL drift on restart.

`BGREWRITEAOF` compacts the AOF by materializing the current live keyspace into a temporary RESP
stream, fsyncing it, atomically replacing the active file, and reopening the append descriptor.
When the AOF is enabled, each write command holds the AOF write barrier exclusively while it
mutates memory and appends its records, so the AOF order always matches the order writes were
applied, including the `DEL` records for evicted keys. Compaction takes the same barrier, so
replay order also stays correct for non-idempotent commands such as `INCR`. Reads never take it.

`SAVE` writes a RESP-command snapshot through a temporary file and atomic rename. When AOF is
enabled, it records a manifest containing the AOF byte offset covered by the snapshot. Startup loads
the snapshot only if the manifest still matches the current AOF and then replays the AOF tail from
that offset. AOF rewrite removes old manifests because compaction changes byte offsets.

## Observability

The MVP exposes basic metrics through `INFO`: uptime, connected clients, commands processed,
approximate memory, expired keys, keyspace counts, and AOF status. Logs are structured text emitted
to stderr with component and level fields.
