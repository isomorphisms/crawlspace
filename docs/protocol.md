# Native transport protocol

All integers are unsigned 32-bit values in network byte order. All counted
byte strings are a length followed by exactly that many bytes. The daemon
accepts one request per loopback TCP connection.

## `CSP1`: command execution

`CSP1` remains the original command request:

1. four bytes `CSP1`;
2. counted bearer token;
3. argument count;
4. one counted byte string per argument.

The response remains its original stream of counted output chunks, a zero
length, and the remote exit status. Capability discovery does not change this
layout and cannot be requested through it.

## `CSP2`: capability discovery

The first discovery request has this exact layout:

1. four bytes `CSP2`;
2. counted bearer token, from 1 through 256 bytes on the wire;
3. operation number: `1` means `discover capabilities`, and `2` means
   `report native control-plane runtime identity`;
4. expected daemon identity length, either `0` or `16`;
5. the expected 16 identity bytes when the length is `16`.

No command, path, Binder method, or open-ended capability name appears in this
request. An authenticated operation number outside the compiled operation
allowlist receives `operation denied`.

The response begins with four bytes `CSR2` and one status number:

| Number | Meaning |
| ---: | --- |
| 0 | ready; no prior identity was supplied or it matches |
| 1 | restarted; the supplied identity differs |
| 2 | bearer token denied |
| 3 | malformed request |
| 4 | authenticated operation denied |

Denied and malformed responses stop after the status. A ready or restarted
response continues with:

1. discovery schema version, currently `1`;
2. daemon UID;
3. counted 16-byte daemon identity;
4. capability count;
5. each capability as a counted UTF-8 byte string.

Schema version 1 emits only this compiled allowlist:

- `crawlspace.discovery.v1`
- `crawlspace.run.absolute-path.v1`
- `crawlspace.runtime-identity.v1`
- `crawlspace.run-bounded.v1`

The list describes operations understood by this daemon. It grants no new
authority. In particular, it makes no claim about Binder, root, SELinux
permission, a particular executable, or an Android service.

## Authentication and authorization

The daemon loads one token file at start and keeps the bytes in memory. Leading
and interior whitespace remain part of the token; one trailing run of CR/LF is
removed. Empty files and files that fill the 256-byte read buffer are rejected.
The token is never printed or returned. Comparisons examine the complete
received and expected lengths without an early mismatch exit.

Possession of this token authorizes both current operations for the daemon
identity: bounded discovery and the existing absolute-path command request.
Discovery does not mint a token, narrow a token, or turn a reported capability
into a grant. Rotate the token file and restart the daemon to revoke the old
token.

The scope is deliberately named `local-bearer-token`. TCP loopback does not
expose Unix peer credentials. The protocol sends the bearer token to the
listening process without a protected channel, so a process that replaces the
listener can impersonate the endpoint and receive the token. The random daemon
identity only lets a caller compare this response with one it previously saw;
it is not cryptographic authentication. Binder, Unix peer credentials, and a
root bootstrap remain outside this protocol version.

## Timeouts and absence

The discovery client applies one timeout to connection establishment and socket
reads/writes. `CSP1` command connection establishment uses the same bound, but
its response stream has no I/O timeout, preserving commands that run silently
for longer. The daemon applies the timeout to each accepted socket, preventing
a partial request from holding the single request loop forever. The default is
5,000 ms.
`CRAWLSPACE_TIMEOUT_MS` may select 1 through 60,000 ms; other values are usage
errors.

The discovery CLI reports machine-readable availability outcomes:

| Outcome | Output | Exit status |
| --- | --- | ---: |
| no listener/refused route | `status=unavailable`, `reason=daemon-absent` | 69 |
| connect/read/write timeout | `status=unavailable`, `reason=timeout` | 124 |
| token or operation denial | `status=denied` | 77 |
| malformed protocol response | diagnostic on stderr | 65 |

`status=restarted` is a successful response with exit status 0. The caller must
discard assumptions tied to the old identity and use the capability list in the
new response. A caller that supplies no prior identity receives `status=ready`
because it requested no continuity comparison.


## Runtime identity operation

Authenticated operation `2` uses the same expected-start-identity comparison
and the same ready/restarted status. Its payload is deliberately separate from
the capability list:

1. identity schema version, currently `1`;
2. UID of the listener-owning daemon;
3. PID of the listener-owning daemon;
4. counted 16-byte per-start identity;
5. counted role string, currently `native-command-bridge`;
6. counted authority string, `shell` or `root`;
7. counted build ID compiled into the binary.

The CLI renders this as `crawlspace identify [EXPECTED_DAEMON_ID]`. The PID is
not a stable identity and can be reused. The random start identity distinguishes
daemon starts; the build ID identifies source provenance. Consumers that need a
stable process handle must use both the relevant generation identity and their
own operation identity rather than a PID alone.

This report describes Crawl Space's native command bridge only. It does not
assert the version or generation of the installed Shizuku manager or its running
server.

## Concurrent control-plane handling

The listener forks a short-lived connection handler for each accepted request.
A long `CSP1` command therefore does not prevent new discovery/identity
requests from being accepted. The listener and accepted sockets are
close-on-exec, and the command child explicitly closes the control connection
before `exec`.

The listener process reaps completed connection handlers. A handler resets
`SIGCHLD` before it starts a command so it can still wait for the command's
actual exit status.

The acceptance test proves two Longview-relevant properties:

- capability discovery remains responsive while a command is still running;
- killing the listener makes the port disappear even while an already accepted
  command continues to completion.

This is not yet an asynchronous retained-worker protocol. `CSP1` still couples
one client connection to one command response, and stdout/stderr remain combined.


## `CSP3`: bounded synchronous command execution

`CSP3` is a separate primitive from the legacy `CSP1` stream. It does not
create a durable worker or retained result. It gives a caller one bounded,
synchronous execution with stdout and stderr kept separate.

Request layout:

1. four bytes `CSP3`;
2. counted bearer token;
3. timeout in milliseconds, 1 through 60,000;
4. stdout retention limit, 0 through 1,048,576 bytes;
5. stderr retention limit, 0 through 1,048,576 bytes;
6. argument count;
7. one counted byte string per argument.

The executable must still be an absolute path. Arguments remain argv data; the
protocol does not interpolate them into a shell program.

The successful response starts with `CSR3`, status `0`, schema version `1`,
flags, remote exit status, counted stdout, and counted stderr. Flags are:

- bit 0: the deadline expired during execution or output collection;
- bit 1: stdout exceeded the retained prefix;
- bit 2: stderr exceeded the retained prefix.

The daemon continues draining output after a retained prefix fills so a noisy
child cannot deadlock merely because its output limit was reached. The client
returns 124 for timeout and 75 when either stream was truncated; otherwise it
returns the remote exit status.

The same deadline covers the direct child and both pipes. A child may close
its streams before it exits, or exit while descendants still hold the pipes.
At the deadline the handler stops collecting output and targets only its
own unreaped direct child. Descendants may survive. The timeout does not
promise process-tree cancellation. During the response, the client allows
the worker timeout plus `CRAWLSPACE_TIMEOUT_MS` for each idle socket wait.
Transport failure (125) leaves the operation's result unknown.

CLI form:

```sh
crawlspace run-bounded 5000 65536 65536 /system/bin/id
```

This operation deliberately does not define IB task identity, retry policy,
caller-loss policy, committed storage, or late result reopening. Those belong to
the later Longview worker/result contract.
