# Portable developer tools

[Русская версия](README.ru.md). English is authoritative.

[Kraken ticker decoder](../kraken/README.md) describes the optional gateway decoder.

See the [NetTest comparison](../../docs/NETTEST-REFERENCE.md) for Java QD record publication and dxFeed event API benchmarks.

The [record NetTest](../nettest/README.md) runs finite QTP producer and consumer benchmarks against exported schema bundles. Its STREAM measurement runner checks delivery with Java QD and captures per-process resource samples.

The [Quote/STREAM publisher controls](../nettest/README.md#quotestream-publisher-controls)
expose independent delivery byte budgets and TCP_NODELAY for controlled comparisons.

The [schedule production oracle](../upstream/schedule-oracle/README.md) captures/verifies the complete pinned constructor grammar, named/default rules and timezone identities against Java 8. No arguments, EN/RU help and Get-Help require no inputs and start no Java. The [schedule console example](../../examples/schedule_rules/README.md) demonstrates installed public API use; no arguments and `--help`/`--help-ru` perform no context initialization.

The [Trade production oracle](../upstream/trade-oracle/README.md) observes composite/regional fields, raw slots, time/flags/defaults and direct business doubles. Noargs/ENRU/Get-Help starts no Java; Capture/Verify uses four explicit paths, finite subprocess limits and fresh private run directories.

The [field conversion oracle](../upstream/field-conversion-oracle/README.md) captures/verifies
actual numeric, physical-slot, nullable String and missing-field behavior. Noargs, EN/RU help
and Get-Help require no operational inputs and start no Java process.

The [event-time oracle](../upstream/event-time-oracle/README.md) checks optional Quote
Sequence/nanoseconds, second/millisecond business times, Profile defaults and regional
Quote routing through production Java delegates. No arguments, `-Help`/`-HelpRu` and
`Get-Help` require no operational paths and start no Java work.

The [market-symbol oracle](../upstream/market-symbol-oracle/README.md) captures and verifies
exact nullable UTF-16 base/exchange operations against pinned production Java classes.
Its `-Help`/`-HelpRu` modes require no inputs and start no work.

The [market-attribute oracle](../upstream/market-attribute-oracle/README.md) separately verifies
generic attribute queries/edits, exact UTF-16 ordering, malformed blocks and null keys.
Its `-Help`/`-HelpRu` modes require no inputs and start no work.

[Explicit runtime dependency provisioning](../deps/README.md) prepares the pinned Asio/c-ares source profiles in a caller-selected cache; ordinary configure and disabled mode perform no acquisition. EN/RU help, offline/cache failures and retained staging are documented there.

The optional [public feed example](../../examples/feed_quote/README.md),
`qdcxx-feed-demo`, uses library-owned progress and typed Quote subscriptions.
Enable `ORG_TTLDTOR_QDCXX_BUILD_FEED_API=ON` with CLIENT/RUNTIME/RECOVERY;
`--help` (also no arguments) and `--help-ru` perform no SDK/DNS/connection work.
`--run` starts a finite plain-TCP session. Its guide documents arguments, output,
exit codes, system DNS and shutdown; TLS/HISTORY are outside this high-level example.

The [HTML/API documentation builder](../docs/README.md) uses CMake and Doxygen without Python or a compiler.
`cmake -DHELP=ON -P tools/docs/Build.cmake` prints help without inputs or side effects.
A normal build writes only the selected documentation output; the builder guide describes parameters,
limits and exits. Standalone checks run through `tools/docs/Tests.cmake`.

The optional [runtime feasibility projects](../../tests/conformance/transport/runtime-feasibility/README.md)
check pinned DNS/TCP/TLS mechanisms, synthetic certificates, cancellation and dependency-OFF boundaries.
Each is a separate default-OFF CMake project; neither adds a production transport target to the root build.

For the root's optional production TCP target, use the separate
[SDK preparation guide](../../cmake/runtime-profile/README.md) and
[build/package instructions](../../docs/CPP-BUILD.md#optional-tcp-runtime).

The opt-in [subscription client](../../docs/SUBSCRIPTIONS.md), `qdcxx-connect`,
preserves its default controlled plain STREAM mode. Explicit `--mode recovery`
adds STREAM/TICKER/HISTORY receiving, finite retries, reset notices and draining;
verified TLS and external JSON schemas have separate build switches. Both modes
provide generic records and prepared Quote/Profile output. Native EN/RU help runs
without input/network work. See the [output format](../../spec/cli/RECOVERY-OUTPUT.md)
and [controlled TLS host profile](../../spec/cli/TLS-HOST-PROFILE.md).

The standalone [Quote subscription example](../../docs/SUBSCRIPTION-RECEIVER.md) builds
against an installed package and uses the prepared receiving facade and existing TCP recovery.
Its source project is [examples/subscriptions/receiver/CMakeLists.txt](../../examples/subscriptions/receiver/CMakeLists.txt);
`qdcxx-quote-subscription --help` (or no arguments) shows usage without startup work,
and `--help-ru` provides Russian help. The example's explicit settings document its
finite workload, retry, DNS and drain policies; TLS is outside this example.

The optional [native session control verification](../upstream/live-session-oracle/README.md)
compares native protocol/heartbeat output with actual locked Java callbacks, including descriptor
inheritance and synthetic authorization redaction. It runs offline with explicit prepared providers.

The optional [native subscription parser verification](../upstream/subscription-writer-oracle/README.md)
compares native composer captures with actual locked Java callbacks/time reads without sockets.

The optional [subscription production oracle](../upstream/subscription-oracle/README.md) captures
locked Java wire/collector/session behavior offline and compares exact indexed fixtures. It has
its own explicit JDK 8/CMake/PowerShell prerequisites; ordinary native builds do not invoke it.

The native `qdcxx-run-utc` logger and [CMake formatter](../format/CPP.md) require no Python or
PowerShell in their command trees. Prerequisites are CMake 3.25+, a C++23 compiler and its native
build tools; formatting additionally needs Git and explicitly supplied native Uncrustify 0.83.0
and clang-format 20.1.8. Nothing is installed globally. These developer executables have no
production-library dependencies. Root `BUILD_TESTING=OFF` neither builds them nor fetches doctest.

The [IPF value oracle](../upstream/ipf-value-oracle/README.md) captures/verifies pinned Java field and typed-conversion behavior; its standalone -Help starts no Java or I/O work.

The [plain IPF reader oracle](../upstream/ipf-reader-oracle/README.md) captures/verifies named local grammar, UTF-8 and complete-prefix outcomes; `-Help`/`-HelpRu` start no Java or working I/O.

[Explicit IPF transfer dependency preparation](../deps/IPF-TRANSFER.md) provides pinned Boost1.92.0 sources, a standalone static URL build, EN/RU helper help, offline/cache checks and a sealed relocatable private SDK. It adds no production transfer API and performs no acquisition in ordinary configure or dependency OFF mode.

The [symbol stripe production oracle](../upstream/stripe-oracle/README.md) observes pinned MONO/HASH/RANGE grammar, symbol selection, all stripe leaves and filter overlap with explicit JDK8/reference/logger/run inputs. No arguments or standalone EN/RU help starts a workload.

## First build

Run from the repository root. This bootstrap is the explicit first-build logging exception:
it records UTC phase bounds, argument lengths, commands, exits and separate raw stdout/stderr,
without per-line timestamps. It does not need a prebuilt logger, root CTest or doctest.

Windows with Visual Studio 2022, from an ordinary terminal (PowerShell may be the interactive shell):

```text
cmake "-DBINARY=.work/dev" "-DLOG=.work/dev-bootstrap.log" "-DGENERATOR=Visual Studio 17 2022" -DCONFIG=Release -P tools/dev/Bootstrap.cmake
.work/dev/Release/qdcxx-run-utc.exe --log .work/configure.log -- cmake -S . -B .work/build "-GVisual Studio 17 2022" -A x64
.work/dev/Release/qdcxx-run-utc.exe --log .work/build.log -- cmake --build .work/build --config Release
.work/dev/Release/qdcxx-run-utc.exe --log .work/test.log -- ctest --test-dir .work/build -C Release --output-on-failure
```

Linux, from a POSIX shell with GCC and Ninja:

```sh
cmake -DBINARY=.work/dev -DLOG=.work/dev-bootstrap.log -DGENERATOR=Ninja -DCONFIG=Release -P tools/dev/Bootstrap.cmake
.work/dev/qdcxx-run-utc --log .work/configure.log -- cmake -S . -B .work/build -G Ninja -DCMAKE_BUILD_TYPE=Release
.work/dev/qdcxx-run-utc --log .work/build.log -- cmake --build .work/build --parallel 6
.work/dev/qdcxx-run-utc --log .work/test.log -- ctest --test-dir .work/build --output-on-failure
```

An existing reviewed doctest source can be supplied with `-DFETCHCONTENT_SOURCE_DIR_DOCTEST=<path>`.
Otherwise the root test build uses its unchanged pinned FetchContent dependency. The standalone
bootstrap never fetches it. `CONFIGURE_ARGS` optionally accepts a JSON array of extra CMake arguments.
Quote complete `-DNAME=value` arguments in PowerShell, especially when passing them after `--`.
The [optional Windows scripts](../format/CPP.md) remain usable for acquisition and historical runs.

## Logger contract

Invocation: `qdcxx-run-utc --log PATH -- COMMAND [ARG ...]`. No arguments and standalone `--help`
print identical stdout, empty stderr and exit 0, without file access. Nonempty invalid arguments
return 2; failed help output returns 1. Executable and argument vector are passed without a shell.
The command inherits cwd and environment with only its `TZ` replaced by `UTC`. Windows uses native
Unicode argv, independently of the active code page. Parent environment and host timezone are unchanged.

Both streams are drained concurrently and decoded independently as incremental UTF-8 with replacement,
without BOM detection. A UTF-8 BOM is retained as text; UTF-16 BOM bytes are invalid UTF-8. CR, LF and
CRLF delimit lines, including boundaries split across reads. Final unterminated fragments remain
separate. Order within a stream is preserved; cross-stream order is unspecified. Each emitted line
has an ISO 8601 UTC millisecond timestamp ending in `Z`. Log and mirrored stdout use UTF-8, LF and
no file BOM. COMMAND contains JSON-escaped argv/cwd; EXIT records a normal child result. These are
text logs, not raw captures; raw inspector output remains separate.

Normal child exits, including 37, propagate. POSIX signal termination maps to `128 + signal`.
Launch, destination, cancellation or cleanup failure returns 1 with `UTC LAUNCHER FAILED:` on stderr
when that destination permits it. Ownership exists before execution: a suspended Windows process
is assigned to a kill-on-close job before resume; a POSIX child establishes its session before exec.
Root exit is observed independently of stream EOF; remaining owned descendants are terminated on
completion and failure. Cleanup has one five-second grace from root exit or detected destination
failure; failure to confirm completion returns 1. Linux adopts/reaps owned orphan descendants.

Linux cleanup enumerates the original session through `/proc`, including descendants that call
`setpgid` without leaving that session. The exited root remains unreaped until the session is empty,
reserving its PID/session ID. Signals and descendant waits use process descriptors to prevent PID reuse
from redirecting cleanup. This requires readable `/proc`, a waitable root (`SIGCHLD` must not be ignored
or use `SA_NOCLDWAIT`), and native `pidfd_open`, `pidfd_send_signal`, and `waitid(P_PIDFD)` support
(Linux 5.4 or later with those capabilities permitted). Missing capabilities fail before child execution;
there is no unsafe numeric-PID fallback. The kernel interfaces are documented in
[pidfd_open(2)](https://man7.org/linux/man-pages/man2/pidfd_open.2.html),
[pidfd_send_signal(2)](https://man7.org/linux/man-pages/man2/pidfd_send_signal.2.html), and
[waitid(2)](https://man7.org/linux/man-pages/man2/waitid.2.html).

The deadline remains active through final EXIT output and log closure. A stalled destination is
cancelled after four seconds, reserving the last second for confirmed cleanup. Native log writes
have no userspace buffer and do not request durable `fsync`; a POSIX FIFO log requires an existing
reader before launch. Stalled stdout pipes and a stalled Linux log FIFO have executed regression tests.
Failure/usage diagnostics on stderr are best effort: the launcher waits at most 100 milliseconds for
an owned native writer, then exits with the authoritative status even if stderr remains full.
The writer uses no stdio locks and is discarded by immediate process exit if still blocked.

SIGINT/SIGTERM and Windows CTRL_C/CTRL_BREAK request bounded cleanup. Deliberately escaped POSIX
sessions, externally forced launcher termination and uninterruptible kernel/device failures are
outside this guarantee. Windows console-close/forced termination is not graceful cancellation.
macOS has received source inspection only; no build or runtime support claim is made.
The unqualified non-Linux POSIX branch retains process-group cleanup; it does not implement the Linux
same-session guarantee and is not a supported/qualified launcher platform in this task.

## Exact native Linux formatters

Caller-provided exact executables are the portable route. The following local archive route was used
on Ubuntu 24.04 x86_64. It uses `curl`, `sha256sum` and native CMake archive extraction; neither
conda, pip, Python nor PowerShell is invoked. Archive packaging does not add a runtime dependency.
The binaries use the host C/C++ runtime; other distributions/architectures need separately verified
exact binaries. URLs, archive and executable hashes are in the tool receipt.

```sh
mkdir -p .work/native-format/uncrustify .work/native-format/clang
cd .work/native-format
curl -fL https://api.anaconda.org/download/conda-forge/uncrustify/0.83.0/linux-64/uncrustify-0.83.0-h54a6638_0.conda -o uncrustify.conda
echo '556ea427c375c2b9eb3122b19a1ce0891d535ad51a196f25c73786bb1d7c5156  uncrustify.conda' | sha256sum -c -
cd uncrustify
cmake -E tar xf ../uncrustify.conda
cmake -E tar xf pkg-uncrustify-0.83.0-h54a6638_0.tar.zst
cd ..
curl -fL https://files.pythonhosted.org/packages/a6/77/786aa0fc8a75d8ce94966bb33e44c63fec1964cbf343ee862ed6a5be38c1/clang_format-20.1.8-py2.py3-none-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl -o clang-format.whl
echo '7c6bcb7e01ba4f05a4c980fda147b330f7e4833c2aea8c92a0c2df9573ae7afe  clang-format.whl' | sha256sum -c -
cd clang
cmake -E tar xf ../clang-format.whl
chmod +x clang_format/data/bin/clang-format
cd ../../..
cmake -DUNCRUSTIFY=.work/native-format/uncrustify/bin/uncrustify -DCLANG_FORMAT=.work/native-format/clang/clang_format/data/bin/clang-format -DMODE=Check -P tools/format/Format-Cpp.cmake
```

Use a shell with failure checking (`set -e`) or stop after any failed download/hash/extraction command.
Acquisition is separate from formatter execution; the driver neither downloads tools nor substitutes versions.

## Verification entry points

Root CTest retains the old suites and adds logger, formatter, coverage and trace-audit contracts.
The normal formatter test uses native fake tools for negative controls; supply both
`ORG_TTLDTOR_QDCXX_UNCRUSTIFY` and `ORG_TTLDTOR_QDCXX_CLANG_FORMAT` at configure time to add real
pipeline checks. Supplying only one is an error. The full acceptance matrices supply both.

`tests/conformance/tooling/matrix.cmake` takes ROOT, fresh RUN/EVIDENCE paths, native GUARD/LOGGER,
DOCTEST source and UNCRUSTIFY/CLANG_FORMAT paths. It runs all required compiler profiles and all
eight testing/QTP/TAPE combinations through `--deny-interpreters`. `guard.cmake` separately checks
real interpreter paths, PATH lookup, swallowing descendants and an interpreter-launching formatter;
debuggers cannot nest, so these guard controls are not run inside another tracer. The original
guard interface remains Python-only for historical reproduction. This is image-denial workflow
evidence, not a security sandbox against renamed or embedded interpreters.
`recheck.cmake` rebuilds existing matrix profiles and reruns their complete applicable CTest inventories
after tooling corrections, keeping the original evidence intact. It also repeats standalone bootstrap,
real formatting and exact trace audits; fresh RUN/EVIDENCE directories are required.

[Coverage](../../tests/conformance/tooling/COVERAGE.md) maps named obligations;
[validation](../../tests/conformance/tooling/VALIDATION.md) records executed commands, results and
limitations. Initial verification and self-review do not establish independent acceptance. Java tooling,
remaining manual Python checks and historical artifacts retain their existing requirements.

## Offline Java producer tooling

The [production tape corpus](../upstream/real-tape-corpus/README.md) provides separately pinned
baseline/current producers, deterministic offline FileWriter/FileReader fixtures, Capture/Verify,
bounded processes and negative checks. Windows working modes require PowerShell, JDK 8, Maven
and an explicit native UTC runner; help is portable. It is independent of native configure/build/CTest.
Its launcher, help regression and process-lifetime regression scripts document their parameters,
outputs, exit codes and side effects with `-Help` and `Get-Help -Full`.

## Ordinary real-tape acceptance

The [real-tape comparator](../upstream/real-tape-acceptance/README.md) checks complete native
version-7 projections and the strictly validated old-eight-type ordinary subset of explicit version8
against the locked production Java reader. CppMode selects native projection independently from the
Java NONE/MESSAGE source-time policy; flags must be0 and removal absent. Its maintained
acceptance and process-ownership checks are documented beside the comparator. Windows working
modes require an explicit native UTC runner, JDK 8, a prebuilt locked producer and a native
inspector; help needs no working input. Exact child stdout/stderr remain separate raw files.
The named ordinary corpus, including both actual STREAM/MESSAGE producers, passed complete acceptance.
Additional payloads/flags/collectors are outside this comparator; its exact scope is documented beside it.

## Optional tape containers and production oracle

The tool-private [closed-container component](../../spec/protocol/TAPE-CONTAINERS.md) provides
bounded GZIP/strict ZIP32 pull decoding independently of core/protocol and replay. Build it with
`ORG_TTLDTOR_QDCXX_BUILD_TAPE_COMPRESSION=ON` and either the tape-inspection target or tests selected.
The default OFF and ON without a selected consumer neither acquire zlib nor enable C. An optional
`ORG_TTLDTOR_QDCXX_ZLIB_ARCHIVE` names the exact local zlib 1.3.2 archive; CMake verifies its pinned
SHA-256, version and license. Arbitrary FetchContent source overrides and system zlib discovery
are refused. The target exports its C++23 header requirement. It is a component API; the explicit
[owning inspection profile](../../docs/TAPE-INSPECT.md#owning-self-contained-sources-and-output-version-9)
composes operational file/container/companion selection.

[tape-container-oracle](../upstream/tape-container-oracle/README.md) captures actual production
FileWriter/FileReader/StreamCompression observations at either accepted pin without rebuilding or
writing upstream sources/classes. It requires PowerShell 7.4 on Windows, JDK 8, fourteen existing class
roots and an explicit native UTC logger. `-Help`, no arguments and `Get-Help -Full` require no work
inputs; the README describes Capture/Verify, parameters, exit codes and retained evidence.

Its help regression runs explicitly from the repository root, outside the interpreter-free native
configure/build/CTest tree:

```powershell
cmake "-DPWSH=pwsh" "-DSCRIPT=tools/upstream/tape-container-oracle/Invoke-Oracle.ps1" "-DRUN=.work/container-oracle-help" -P tests/conformance/compressed_oracle_help.cmake
```

[Captures](../../tests/fixtures/protocol/tape-containers/CAPTURES.md) and
[validation](../../tests/fixtures/protocol/tape-containers/VALIDATION.md) separate production
observations, native component checks and remaining integration acceptance.

## Bounded companion scanner and header admission

The tool-private [LONG/TEXT scanner](../../spec/protocol/SIDECAR-TIME.md) is available as
`qdcxx_tape_sidecar` when tests or tape inspection are selected. It has no optional dependency,
clock or I/O. `TapeExternalTimePolicy::SIDECAR` separately admits exact companion-time headers in
binary-catalog readers; the original constructor signatures still refuse them. The separate owning inspection profile composes
source pairing and chronological time selection; this scanner remains I/O-free.

Native tests `sidecar_scanner`, `sidecar_policy`, `sidecar_allocation` and `sidecar_windows_include`
cover finite parsing/admission, allocation ordering and Windows-header compatibility. With the
optional compression component enabled, `sidecar_paired_owner` additionally checks real container/
parser cleanup and cancellation with instrumented close/flush boundaries. These component tests
remain distinct from full CLI file ownership, chronological mark application and corpus acceptance.

## Owning finite tape inspection

The explicit [self-contained source profile](../../docs/TAPE-INSPECT.md#owning-self-contained-sources-and-output-version-9)
composes ordered native files, optional containers and explicit NONE/MESSAGE/FIELD/LONG/TEXT timing.
Enable `ORG_TTLDTOR_QDCXX_BUILD_TAPE_INSPECT`; JSON and replay may remain OFF. Compression OFF retains NONE
and refuses explicit GZIP/ZIP before source work. The unchanged executable's standalone `--help` lists
all profile selectors, finite limits/defaults, units, side effects and exits without working inputs.

`source_sequence_cli`, `source_sequence_io` and `source_sequence_large` are native CTest regressions.
The large test owns a small streamed temporary source and validates canonical bytes without retaining
whole output. Resource reservations and separately measured OS RSS remain distinct observations.


## Local IPF writer oracle

The [maintained writer oracle](../upstream/ipf-writer-oracle/README.md) captures/verifies deterministic
Java writer bytes and reader projections, including explicit lossy/rejected value boundaries.
Use its built-in `-Help`/`-HelpRu` without inputs; optional NativeDirectory reads actual emitted
native writer files through the pinned Java reader. No network, SDK build or new dependency runs.

- [Event-source oracle](../upstream/event-source-oracle/README.md): source identity capture/verify and standalone noargs/EN/RU help regression.

- [Order source/index oracle](../upstream/order-index-oracle/README.md): production record mappings, index packing and source IDs; standalone noargs/EN/RU help.

- [Order-source capability oracle](../upstream/order-source-capability-oracle/README.md): publication/full-book and specific-source values; EN/RU help without inputs, Verify default, JDK8/production classes, heap128MiB/60s, exit0/1.
- [Candle-period oracle](../upstream/candle-period-oracle/README.md): production aggregation types, numeric boundaries and exact period text; input-free EN/RU help.

- [Option-chain oracle](../upstream/option-chains-oracle/README.md): production profile grouping, series/strike ordering and selection; noargs/EN/RU help without inputs, bounded JDK8 capture/verify.
- [Candle-attribute oracle](../upstream/candle-attributes-oracle/README.md): production values and symbol operations; input-free EN/RU help, Verify default, JDK8, heap128MiB/timeout60s, exit0/1.

- [CFI and additional underlyings oracle](../upstream/glossary-oracle/README.md): Production glossary oracle: CFI, AdditionalUnderlyings, noargs/EN/RU help, JDK8, heap128MiB/60s, Git30s.

- [Price-increment oracle](../upstream/price-increments-oracle/README.md): capture/verify actual Java8 price rules; input-free `-Help` and `-HelpRu`.
- [Candle-symbol oracle](../upstream/candle-symbol-oracle/README.md): full production factories/getters/identity and raw getter bits; safe noargs/EN/RU help, Verify default, JDK8, heap128MiB/timeout60s, exits0/1.

- [TradeETH production oracle](../upstream/trade-eth-oracle/README.md): locked production mapping/delegate,
  composite/regional schemas, direct business doubles, flags transitions and bounded Capture/Verify.
  Get-Help and no-argument help need no operational paths.

The [IPF compression fixture oracle](../../tests/fixtures/ipf/compression/README.md) records bounded JDK8 gzip/ZIP and actual IPF outcomes. CompressionOracle --help/--help-ru requires no output path and performs no file, network or native SDK work.

- [CollectorOracle](../../tests/fixtures/ipf/collector/README.md): pinned JDK8/QD collector TSV; explicit --run, input-free noargs/EN/RU help, no network/workers.

- [Summary production oracle](../upstream/summary-oracle/README.md): actual generated delegate plus separately classified corrected long OpenInterest,
  default/tiny/int schemas and regional absence; input-free EN/RU help, bounded Git/Java Capture/Verify.

- [Summary OI long reference](../upstream/summary-oracle/README.md#corrected-openinterest-long-reference): separate Invoke-OpenInterest.ps1, input-free EN/RU help and bounded Capture/Verify; preserves raw delegate observations under ADR-0010.

- [ConnectionOracle](../../tests/fixtures/ipf/live/README.md): pinned JDK8/QD live/conditional/carryover observations, input-free EN/RU help, bounded owned loopback/server/handler threads.

- [Schedule query and filter oracles](../upstream/schedule-query-oracle/README.md): actual Day/Session/range/DST/hot-update and filter projections, explicit2026f data differences, input-free EN/RU help; bounded JDK8 capture and comparison.
- [Schedule query example](../../examples/schedule_queries/README.md): explicit pinned data initialization, owning Day/Session values and input-free --help/--help-ru.

- [CompletionWaitOracle](../../tests/fixtures/ipf/live/README.md): pinned JDK8 first-snapshot wait/interrupt/close observations; input-free EN/RU help, one owned temporary regular file, finite owned thread cleanup; no network.

The [event-text oracle](../upstream/event-text-oracle/README.md) captures/verifies actual explicit-context event/value output, per-case JDK numeric version changes and three fresh-instance TimeFormat cache corrections. No arguments, EN/RU help and Get-Help require no working paths and start no Java. The [UTF-8 console example](../../examples/event_text/README.md) prints a complete owned string through std::cout; its input-free help starts no context/provider work.

The [production selector oracle](../upstream/selector-oracle/README.md) checks pinned Java8 typed identity, source/regional/wildcard delegate demand and signed time bounds. Noargs/ENRU/Get-Help needs no inputs and starts no Java; four operational paths, heap128MiB/60s, fresh evidence and Capture/Verify are documented with the tool.

The [serialized attachment oracle](../upstream/attachment-oracle/README.md) captures/verifies actual Message/Configuration standard-record bodies and Java Object access separately. Input-free EN/RU help starts no Java; bounded Capture/Verify retains exact class/resource inventories and raw wire/tape fixtures.

- [Subscription observer oracle](../upstream/subscription-observer-oracle/README.md): actual pinned production introspection/change callbacks, reentry/exception traces, bounded capture/verify and no-input EN/RU help.
- [Feed filter oracles](../upstream/feed-filter-oracle/README.md): QD grammar/classifier, IPF identity/update and source-config production witnesses with finite resources, immutable class inventories and no-input EN/RU help.
- [Configuration version oracle](../upstream/configuration-version-oracle/README.md): actual production collectors/delegate, first-negative default event, signed bounds, batch and STREAM; native Feed tests cover late-subscription
cache replay. Input-free EN/RU/Get-Help, bounded JDK8 Capture/Verify with exact class/resource inventories.

- [Endpoint configuration oracle](../upstream/endpoint-configuration-oracle/README.md): actual pinned address/property/lifecycle consumers, owned loopback, finite Capture/Verify and EN/RU help.

- [Server aggregation oracle](../upstream/server-aggregation-oracle/README.md): production Java public bounds, full/delta/reset/clamp, TimePeriodInfo and real reconnect; input-free EN/RU help, bounded Capture/Verify.

- [Time-series oracle](../upstream/time-series-oracle/README.md): pinned Java8 identity/range/capability and inheritance, bounded Capture/Verify and input-free EN/RU help.

- [HISTORY receiver oracle](../upstream/history-receiver-oracle/README.md): actual standard TimeAndSale delegate and collector, two ranges and exact Java-composed wire, bounded Capture/Verify and input-free EN/RU help.

- [SpreadOrder and AnalyticOrder oracle](../upstream/order-variants-oracle/README.md): variants, explicit sources and independent FIELD time.
- [Order production oracle](../upstream/order-oracle/README.md): complete source/index, physical VOID mapping,
  actual HISTORY parser/delegate values, numeric/FOB/flags/removal boundaries; input-free EN/RU help.

- [Callback execution oracle](../upstream/callback-execution-oracle/README.md): actual Java policy inheritance/override, inline and two-worker serial delivery; bounded Capture/Verify and input-free EN/RU help.

- [Attached live HISTORY range oracle](../upstream/live-history-range-oracle/README.md): real public Java range mutations, underlying demand and held callbacks, bounded Capture/Verify and input-free EN/RU help.
- The [OptionSale oracle](../upstream/option-sale-oracle/README.md) captures indexed HISTORY events for pinned Java QD schema variants.

- [NuamTrade oracle](../upstream/nuam-trade-oracle/README.md) captures bounded Java observations with input-free EN/RU help.

- [Time-series query oracle](../upstream/time-series-query-oracle/README.md) captures offline boundary observations with EN/RU help.
- [NuamTimeAndSale oracle](../upstream/nuam-time-and-sale-oracle/README.md) captures indexed sale observations with input-free EN/RU help.

- [NuamOrder oracle](../upstream/nuam-order-oracle/README.md) captures offline indexed-order observations with EN/RU help.

- [OnDemand fixture generator](../upstream/ondemand-oracle/README.md) reproduces exact synthetic request and response bytes with pinned QD, with input-free help in English and Russian.

The [distribution qualification](../../tests/conformance/distribution/README.md) runs native and Java QTP peers on local loopback.
