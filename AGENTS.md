# AGENTS.md

Guidance for AI agents working on this repository -- coding standards only.
Project management (backlog / feedback / decisions) lives in a separate ledger
repository and is intentionally not covered here.

## Reference documentation

Read these before touching code:

- [README](README.md) -- game rules, build/run instructions, protocol overview.
- [doc/protocol.md](doc/protocol.md) -- the wire protocol: frames, packet types,
  every request and notify id, and the rule that only a notify moves state.
- [doc/architecture.md](doc/architecture.md) -- how the modules
  (`QMdmmCore` / `QMdmmNetworking` / `QMdmmBot` / `QMdmmGui` / `QMdmmServer` /
  `QMdmmCtl`) fit together.
- [doc/getting-started.md](doc/getting-started.md) -- building, running a
  server, playing a game end-to-end, client API overview.

## Coding standards

### Private implementations (`<Class>P`)

- A public class's implementation may live in a private class whose name is the
  public one with a `P` suffix: `RoomP` for `Room`, `SocketP` for `Socket`.
  Declare it in `<class>_p.h`, inside the module's `p` namespace (`QMdmmCore::p`,
  `QMdmmNetworking::p`), tagged with that module's private export macro
  (`QMDMMCORE_PRIVATE_EXPORT` / `QMDMMNETWORKING_PRIVATE_EXPORT`), and put the
  implementation in `<class>_p.cpp`. A P type with no out-of-line members -- a
  plain data holder such as `RoomP` or `AgentP` -- needs no `<class>_p.cpp`.
- The public header only forward-declares it (`class ClientP;` / `struct RoomP;`)
  and keeps the instance private -- behind a `d` member, or behind a file-scope
  static in its own translation unit where there is no per-instance state.
  Wrap the forward declaration and the `friend` declaration, if any, in
  `#ifndef DOXYGEN` so neither reaches the published documentation.
- A derived implementation is named `<base P>_<concrete type>`:
  `SocketP_QTcpSocket` / `SocketP_QLocalSocket` / `SocketP_QWebSocket`,
  `SettingsWrapperP_QSettings` / `SettingsWrapperP_QVariantMap`.
- List the private headers and sources in the module's
  `QMDMM<MODULE>_PRIVATE_HEADERS` / `QMDMM<MODULE>_PRIVATE_SOURCES`. The private
  headers are installed (under `include/<Module>/private/<version>`) only when
  `QMDMM_EXPORT_PRIVATE` is on.

### Export macros

- A class that carries the module's export macro already exports its members,
  so do not repeat the macro on a static member function of it. MSVC rejects
  the second marking outright -- C2487, "member of dll interface class may not
  be declared with dll interface" -- while the other toolchains stay silent
  about it, which is how five members came to carry one
  (`LogicConfiguration::defaults()` / `v1()`, `Packet::fromJson`,
  `ClientConfiguration::defaults()`, `ServerConfiguration::defaults()`, all
  cleaned up in `6d5a1f8`). Keep the macro on the class and leave the member
  bare; the headers say why at each of those sites.
- The redundant marking changes nothing about the export surface: the members
  are exported because the class is. Dropping the class-level macro is what
  stops exporting them, so that is not a way to silence MSVC.

### Data member initializers

- Do not give a data member its default in the class body (`LogLevel level =
  LogLevel::Off;`). Such an initializer is part of every constructor the
  compiler writes for the type, so it is compiled into each translation unit
  that constructs it: a header that changes the default changes code the user
  never rebuilt, and one program then runs two different definitions of the
  same constructor. A `= default` constructor written in a header has the same
  problem for the same reason -- the body it defaults to is inline there.
- Put the default in the constructor's mem-initializer list instead, with the
  constructor defined in the `.cpp`. This applies to export-private types as
  much as to public ones: `QMDMMCORE_PRIVATE_EXPORT` narrows who is meant to
  link against a type, not who has already compiled it in.
- The exception is a type that is a plain data aggregate: every data member
  public, no constructor of any kind, no virtual functions, and callers build
  it by aggregate or designated initialization (`setError({.code = ...,
  .errorString = {}})`). There is no constructor of ours for the default to be
  folded into, the class-body initializer is the only way to spell one, and
  the type is data rather than a class with an interface. The exception lasts
  only while the type is that free to change shape: once its ABI is settled, a
  hand-written constructor is no longer available -- adding one stops the type
  being an aggregate, so every call site that builds it with designated
  initializers stops compiling -- and the default in the class body is then
  the default the type is stuck with.
- The exception above leaves two shapes to spell out. A caller that builds the
  type positionally (`setError({Socket::ProtocolError, {}})`) is still
  aggregate initialization, but the weaker half of it: such a call depends on
  the order of the members, which designated initialization does not -- a
  member inserted ahead of the one it passes leaves that call compiling with a
  different meaning, where a designated one stops compiling. Write the
  designated form wherever it fits; the call sites that spell it positionally
  today are all inside macros that raise an error. The other shape is a type
  that is only ever default-constructed -- no call site builds it with
  initializers at all, as with a private struct its owner holds in a
  `std::unique_ptr` and `make_unique`s. It keeps its class-body default too:
  there is no initializer to move into a constructor the type does not have,
  and the exception lasts exactly as long as the type stays an aggregate.
- A pointer default (`QProcess *m_serverProcess = nullptr;`) is not a lighter
  case: it is compiled into the same constructors, so it reads the same way.
- `.clang-tidy` disables `cppcoreguidelines-use-default-member-init` and
  `modernize-use-default-member-init` for this reason: both propose moving an
  initializer the other way, out of the constructor and into the class body.

### Memory management

- Do not use `QScopedPointer` -- it is deprecated in Qt. Use `std::unique_ptr`
  instead. (Already applied in existing code; see commits `dddd2a4` / `2e00107`.)
- Do not use raw pointers for types that are not `QObject`-derived. Use
  `std::shared_ptr` / `std::unique_ptr` etc. instead.

### C-style variadic functions

- Do not write your own C-style variadic function (`(const char *fmt, ...)`)
  or use the `va_list` type anywhere in the codebase. Only *calling* a
  third-party variadic function (e.g. `qWarning("...%d", x)` or
  `QString::vasprintf`) is allowed.
- Variadic macros and template parameter packs are fine.
- For printf-style formatting with a dynamic argument list, use a variadic
  template + `QString::arg` chain instead. See `configError` in
  `QMdmmServer/src/config.cpp` for the canonical form.

### Use of `auto`

- In production code (i.e. `src/`)
  - Do not use `auto` when the concrete type can be written out explicitly --
    write `Protocol::PacketType`, `Client *`, `QList<LogicRunner *>`, etc.
  - `auto` is allowed only in these cases:
    1. The type name is longer than 100 characters. Canonical example: the
       return type of `list2Set` in `qmdmmcore.cpp` is 126 chars --
       `QSet<typename std::remove_cv_t<typename std::iterator_traits<decltype(std::cbegin((const T &)std::declval<T>()))>::value_type>>`.
    2. The type is anonymous and cannot be named -- a lambda or an anonymous
       struct/class.
    3. An upstream library's documentation explicitly requires `auto` -- e.g.
       `qScopeGuard`, whose return type depends on the lambda closure type and
       cannot be spelled out.
  - `auto foo(auto b) { return bar(b); }` template is not allowed even after C++20. use
    `template<typename T> typename decltype(bar(std::declval<T>())) foo(T b) { return bar(b); }`
  - A file-scope string literal is written out as well, and which spelling
    fits is decided by what the code does with the literal's width.
    `constexpr char name[] = "...";` is the spelling for a literal whose width
    is part of the code -- a format counted off into a length beside it -- and
    for one handed to an API that takes the array itself, as `QByteArrayView`
    and `QString` do: the length arrives with the array and is not looked for
    again. `constexpr const char *name = "...";` is the spelling for a literal
    handed to an API that takes a pointer and scans for the terminator, which
    is what `QByteArray` does with it: an array decays on the way in, and
    `cppcoreguidelines-pro-bounds-array-to-pointer-decay` reports that decay
    at each use. `QMdmmNetworking/src/qmdmmtranscript_p.cpp` carries each
    spelling where that rule puts it -- the stamp format and the file suffix
    as arrays, the envelope keys (`direction`, `instant`, `packet`) as
    pointers.
- In test code (i.e. `test/`)
  - Use whatever convenient for testing: `auto` is fine there, including
    `auto *x = new ...` where the concrete type is plain to write out.

### `if` / `while` / `for` conditionals

- Do not use `if (x)` when x is not a boolean value. Use `if (x != nullptr)`
  (for pointers) or `if (x != 0)` (for integers) instead. For classes which
  have `operator bool()`, only use `if (x)` when no other method is available.
  (e.g. for `std::optional<int> o;`, it is forced to use `if (o.has_value())`
  instead of `if (o)`). Same rule applies for `while` and `for` loops.

### Range-based `for` over `std::map` / `std::unordered_map`

- Do not rewrite a `std::map` / `std::unordered_map` walk as a range-based
  `for`. Keep the explicit iterator: `it->first` / `it->second` name the key
  and the value at the point of use, while a range-based `for` hands out a
  pair and reads worse.
- `clang-tidy`'s `modernize-loop-convert` will keep asking for the conversion,
  so annotate the loop instead of converting it:
  `// NOLINTNEXTLINE(modernize-loop-convert): <reason>`. Canonical example: the
  nine loops in `QMdmmCore/src/qmdmmroom.cpp`.

### Source files are pure ASCII

- Comments and identifiers must contain no Chinese (or any other non-ASCII)
  characters.
- User-visible strings must go through i18n: `tr()` in C++ / `qsTr()` in QML,
  with translations in `QMdmmGui/translations/*.ts`. Never hardcode Chinese
  (or any natural-language) strings in code.
- Command-line strings are the exception: the `--help` output and the option
  names, value names and descriptions behind it are not translated. The console
  front ends (`QMdmmServer/src/config.cpp`, `QMdmmBot/src/config.cpp`) and the
  GUI's own command-line handling (`QMdmmGui/src/main.cpp`) write them as they
  are, with no `tr()`. The rule above is about what the GUI shows, not about
  what a program prints to a terminal.

### Code formatting

- C++: run `clang-format -i` (config: `.clang-format`) on files you touched.
- QML: run `qmlformat -i` (config: `.qmlformat.ini`); note a known indentation
  bug -- check the resulting diff afterwards.

### QML property defaults

- Do not give a QML property a JavaScript object literal as its default
  (`property var screenNames: ({})`). `qmlcachegen` compiles such a literal
  into the unit it generates for that file, together with the `QVariantMap`
  constructor, inserts, destructor and copy constructor the literal needs.
  `QMdmmCore` already exports that instantiation -- the `QVariantMap map;`
  member of `SettingsWrapperP_QVariantMap` in `qmdmmsettings_p.h` -- and it is
  not a COMDAT, so MSVC reads the unit's copy as a multiple definition of the
  exported one: LNK2005, then LNK1169, and the Windows link stops. That is
  what the windows-latest cells of `12c0e3c` hit in their Build step; `7d14b3b`
  removed the object-literal defaults and those cells built again (run
  `47125058209` failed, `47160147456` passed).
- The same literal inside a function body is not this: a builder such as
  `GameScene.qml`'s `screenNames()` puts no `QVariantMap` into its unit. Leave
  the property default unset (or `null`) and answer for the unset case in a
  reader: `Battlefield.qml`'s `labelOf()` falls back to the name the room gave
  the seat while `screenNames` is unset, and `PlayerToken.qml`'s `seated` /
  `hasKnife` / `hasHorse` / `healthFraction` / `healthLow` answer for a token
  that holds no seat.
- To tell before the windows-latest cells do, run qmlcachegen on the file and
  read the unit it writes:
  `~/Qt/6.12.0/macos/libexec/qmlcachegen --resource-name qml/X.qml --resource-path . -o out.cpp X.qml`
  (from the module directory, so the resource name and the file agree).
  Without `--resource-path` it prints `No resource path` and writes nothing.
  A unit carrying `QVariantMap` is one that will be linked against the
  exported instantiation. Whether MSVC accepts the link can be read off the
  windows-latest `Build` cell; there is no Windows toolchain here.

### `clang-tidy`

- Test code (`test/`) is not linted. The policy is written
  into the files themselves: each test translation unit carries a
  file-level `// NOLINTBEGIN` / `// NOLINTEND` pair, so the whole tree can be
  scanned without the caller having to remember to filter paths. The `test.h`
  helpers are headers rather than translation units, so they carry no pair.

### `using namespace`

- In production code (i.e. `src/`)
  - Only namespaces whose name ends with `[Ll]iterals` -- e.g.
    `Qt::StringLiterals` -- are allowed for UDL usage in `.cpp` file scope.
  - Other `using namespace` can only appear inside a code block.
- In test code (i.e. `test/`)
  - Use whatever convenient for testing.

### `QStringLiteral`

- In production code (i.e. `src/`)
  - `QStringLiteral` macro was previously heavily used, but got replaced by UDL
    during a modernize process.
  - Use `using namespace Qt::StringLiterals;` and the UDL `u"..."_s` instead of
    `QStringLiteral("...")`
    - For macro usage, see following example
    ```
#define SOME_MACRO(x) \
  if (x)              \
      v << QStringLiteral(x);
    ```
    Above example code should be modified to:
    ```
#define SOME_MACRO(x) \
  if (x)              \
      v << u"" x ""_s;
    ```
  - The same namespace carries the byte-string UDL `"..."_ba` for `QByteArray`.
    It takes a narrow `const char *`, so the literal has no `u` prefix --
    `u"..."_ba` matches no `_ba` overload and does not compile.
- In test code (i.e. `test/`)
  - Use whatever convenient for testing.

### Qt names are always versioned

- Use the versioned spelling for every Qt function and target --
  `qt6_add_executable`, `Qt6::Core` -- never the versionless one
  (`qt_add_executable`, `Qt::Core`).
- The root `CMakeLists.txt` sets `QT_NO_CREATE_VERSIONLESS_FUNCTIONS` and
  `QT_NO_CREATE_VERSIONLESS_TARGETS`, so a versionless name is not something
  that works but is discouraged: the alias is never created, CMake does not
  know the command, and configure fails outright.
- The reason is not that this tree once mixed Qt 5.15 and 6.5. It is that the
  project has to let several Qt versions coexist in a single build pass, which
  versionless names make impossible -- a versionless alias belongs to whichever
  Qt version's `find_package` ran, so only one can win per pass.

### Qt types are never forward-declared

- Do not bring a Qt type in with `class QXxx;` or `struct QXxx;`. Include its
  header instead.
- A forward declaration names its type in the scope it is written in, and that
  is not the scope Qt declares the type in once Qt is built with a namespace:
  Qt's own headers pull that namespace into scope with a `using` directive, so
  an unqualified `QString` here already means Qt's, while a bare declaration at
  global scope introduces a different type that happens to share the name.
- Where a forward-declared type meets Qt's, nothing says so. A
  `closeEvent(QCloseEvent *)` spelled against the global type no longer
  overrides the one it was written for -- with `override` it stops compiling,
  without it becomes a member nobody calls. A member declared with that type
  holds something other than what the class hands it.
- Include the header where the declaration would have gone. The compiler needs
  it anyway, and it is the spelling that cannot part ways from Qt's.

### Fixed-width integers come from `<cstdint>`

- Spell a fixed-width integer `std::int32_t`, `std::uint64_t`, and write
  `#include <cstdint>` in the translation unit that spells the name -- not in
  a header it happens to include, and not left to another header to bring in.
  Which other header pulls `<cstdint>` in is a fact about today's Qt, not a
  fact about this tree.
- The bare `int32_t` / `uint16_t` is not the standard name for it.
  `<cstdint>` declares these in `std`; whether the global namespace also gets
  them is left to each implementation, so code reading the bare name reads
  something the standard does not promise. Nothing here catches that: a name
  a header also declares globally is not an extension, so neither the
  `-pedantic-errors` nor the extended-dialect switch-off in the top-level
  `CMakeLists` has anything to reject.
- Qt has its own spellings of the same widths -- `qint32`, `quint16`, the
  `qlonglong` / `qulonglong` pair -- and ours are written with the std names.
  The Qt spellings stay where Qt's own API hands them back: a value out of a
  `QVariant`, `QElapsedTimer::elapsed()`, a Qt function being overridden. Two
  vocabularies for one width is how a declaration and its definition end up
  disagreeing about which of them they were written with.
- This is not always a rename. Where `std::int64_t` is `long` (an LP64 Linux,
  say) `qint64` was `long long`, and an overload or a comparison that took one
  need not take the other: a `QJsonValue` built from the Qt spelling, or a
  `QCOMPARE` against it, can turn ambiguous rather than merely convert. Say
  which type is meant where the two disagree instead of leaning on the
  conversion.
- The pair is also what a deduced return type trips over. A lambda whose paths
  return the std spelling on one and the Qt spelling on another has two types
  to reconcile wherever `std::int64_t` is `long` while `qint64` is `long long`:
  the compiler stops at the call -- `inconsistent types 'long long int' and
  'long int' deduced for lambda return type` (`940c3e0`, fixed in `a35c4ad`)
  -- and does not say which value mixed them. On Windows and on macOS the
  spellings are one type, so the same code compiles, and a green run there is
  not a reading of the Linux cell.
- Break it on purpose rather than trust that green. Write the sentinel in the
  spelling the declaration did not use -- `long(-1)` where the path beside it
  returns `std::int64_t` -- and the ambiguity shows up on this machine too.
  Copy the file aside to `cmp` against, restore it byte for byte, then `touch`
  it before rebuilding: a restored file whose timestamp is older than the
  object built from the broken version has the build reuse that object.
- `qsizetype` is not in this family. It is the size type of Qt's own
  containers, so it belongs in an expression about `QByteArray::size()` or
  `QList::count()`, not in a parameter, a return type or a stored width of
  our own.

### Doxygen commands use `@`

- Spell every doxygen command with `@` -- `@defgroup`, `@ref`, `@ingroup`,
  `@c` -- and never with a backslash.
- The two prefixes are the same command to doxygen. The reason to pick one is
  that mixing them inside a single comment block reads as if the difference
  meant something, and `@` is what this tree uses.

### Timing constants in tests

- A wait for an event -- a room filling, a match ending, a program exiting, an
  answer arriving -- is bounded by what the slowest thing that will ever run it
  needs, not by what it takes on the machine it was written on. Give the bound
  a name, and put both readings in its comment: what the wait covers on a
  development machine, and what the same wait costs on a CI runner.
- The two are not close. A match is over in a fraction of a second on a build
  tree and takes tens of seconds on a runner, a round costing a second or more
  once sanitised; a packaged trio inside a container deals a round every second
  or so. A bound read off a local timing therefore says "this should be over by
  now" while the run is still playing, and the case fails as if the program were
  wrong. That is not hypothetical: within one week a set of bots was given
  twenty seconds and a packaged room twelve, and every Linux cell of the runs
  that carried them failed.
- `QMdmmBot/test/tst_qmdmmheadlessgame.cpp` is the form to copy: one constant
  per wait, a comment saying what that wait covers, and a file header carrying
  both readings and the failure that taught them.
- A leg that has not run yet has no CI reading to cite: write the number as
  several times the local one and say it is an estimate, so the next failure
  has a number to correct rather than a derivation to redo.
- One wait is not this kind of bound: waiting for something that has already
  happened to be noticed -- reaping a child that has ended, picking up a notice
  that is already on its way. Its length does not track the machine, so it owes
  no readings; say in one sentence why that long is enough.
- This is about the bound on a wait, not about asserting how long something
  took. A measured duration may be compared against the delay you imposed
  yourself -- it cannot come back sooner than the time you held it -- but not
  against a ceiling, because a ceiling is a statement about the machine, and
  the machine the assertion runs on is not the one it was written on.
- That lower bound is only as good as the thing that holds the delay. A
  `QTimer` is a `Qt::CoarseTimer` unless told otherwise, and a coarse timer may
  wake up to 5% sooner than the interval it was given, so a delay it holds is
  not a floor; make it `Qt::PreciseTimer` before relying on one.
- The gate over this section is `.github/scripts/check-wait-bounds.py`. It
  reads the waits in the C++ test translation units and their headers
  (`QTRY_*_WITH_TIMEOUT`, `QTest::qWaitFor`, and the `waitFor*` calls on
  sockets, servers and processes) and the waits in the QML tests (`tryVerify`,
  `tryCompare`). A fixed sleep is not a wait for an event and is outside the
  family: `QTest::qWait`, `QTest::qSleep` and QML's `wait()` hold still for a
  set stretch, so there is nothing for their length to cover. The same gate
  holds each suite's `TIMEOUT` in the `QMdmm*/test/CMakeLists.txt` files above
  the sum of the waits its C++ test sources name, counted as the note in
  `QMdmmCore/test/CMakeLists.txt` defines it.

### Counts in comments and documentation

- A comment or a page that says how many of something there are -- how many
  kinds of configuration section, how many stored keys, how many ways a
  program can end -- is a claim about the code, and it goes false as soon as
  another one is added. Nothing notices: the tree still compiles, the tests
  still pass, and the sentence goes on asserting a count that no longer holds
  until somebody happens to reread it. Either give the enumeration a gate, or
  name the items and write no count at all.
- A gate is a test that reads the text and holds it against the code, so that
  adding one without the other turns it red. `QMdmmServer`'s
  `documentedSettings()` does that for the settings page; the endings
  `QMdmmCtl` reports do it for the command-line page. Both were written after
  the sentence they replace had already gone false.
- Without a gate, name each item and drop the number. `7fa2732` is the shape
  of that failure: a comment counted the kinds of section the page leaves
  out, a correction kept the count and was still wrong, and the fix named
  each leftover section with its own reason, adding that a section written
  later cannot make the sentence false.
- The count is not the only hand-written answer that rots. A page that leaves
  out a member the program takes (`260c94a`), a division of labour between
  exit statuses that does not hold (`bc05248`), a shape predicted for a pair
  of counts that they then did not have (`e1be8bf`) -- each was settled by
  reading the fact off the code instead. Derive it where a gate can hold the
  derivation; where nothing can, name the items and let the number go.
- An absolute claim is a count with the number left off, and it goes
  false the same way. The paragraph written for the protocol page said
  no program in the tree read the round trip time (`887ea08`); the test
  suite read it throughout, and the commit that wrote the sentence had
  itself counted that file among the readers. The correction gave the
  claim a surface that can be checked -- no program that ships reads it
  -- and named its caller (`f24a7a9`). Name the readers, or scope the
  claim to a set you can check; "nothing" is no safer than a number.
- A position in a list is a claim of the same kind -- "the second exit", "the
  last one" -- and moves as soon as something is added before it. Name the
  item instead.

### Test stand-ins and the platform that can tell

- A case that stands in for a program, a console, a socket or a line ending can
  find that stand-in behaving differently on another platform: an answer that
  leaves with the reset because the request was never read (`ef9e732`), a line
  handed to a debugger because no console is attached (`042f007`), an "other"
  line ending that is the same bytes where that is the ending written
  (`566a92f`). The assertion then holds something other than what it was
  written for, and the machine the case was written on is the one that cannot
  tell -- each of those had to be shown there by breaking something on
  purpose, because the reading the other platform gives cannot be had on it.
  When a stand-in rests on what a platform does, the comment names the
  platform that discriminates, so that a green in front of you says what it is
  worth.
- A platform can also hand back no reading at all rather than a different one.
  On Windows the Qt message handler gives a line to the debugger instead of
  stderr whenever no console is attached -- the shape of any process started
  by another one -- so an absence assertion over the child's log passes for
  the wrong reason and a positive one has nothing to read.
  `QT_ASSUME_STDERR_HAS_CONSOLE=1` in the child's environment is Qt's override
  for a parent that reads that stderr itself. The line handed to the debugger
  was found in the server's log-level case (`042f007`); the GUI startup case's
  positive control saw an empty stderr on Windows (`31d5542`) until the
  override went in (`2d0d6d8`). No mutation on macOS makes this reading
  appear -- macOS is the platform that cannot tell -- so the discriminating
  platform's reading is only obtained from its CI cell.
- A case that reads lines a subprocess writes through Qt's message handler --
  the `qWarning` family, a line from the QML engine -- sets
  `QT_ASSUME_STDERR_HAS_CONSOLE=1` in the child's environment, and pairs an
  absence assertion over that log with a positive control on the same channel,
  a line only a working run writes: without one the absence check passes for
  the wrong reason on Windows (`31d5542` caught exactly that kind of pass). A
  new positive control of this kind states which criterion backs it: the
  discriminating platform's CI reading, or an in-tree mutation run on that
  platform's cell.

### Read the state, not a reading of it

- A guard, a report or an assertion can be written in terms of something that
  merely stands for the fact: an arrival order, a search that finds a thing by
  shape, a clock other than the one that expires, the neighbours of a value
  rather than the value. Each of those answers for a state that has moved,
  and nothing about it looks wrong -- the value is there, the comparison
  holds, and the sentence reads as if it had been checked. Read the identity
  off the thing being judged instead.
- The pong reading is where this family is easiest to see. Answers were taken
  in the order they arrived (`25322a8`), so an older ping's answer landing
  late replaced a newer reading; the reading records the stamp it came from
  now, because that stamp is the ping's identity and not the start of a
  measurement. The guard around it then let an equal stamp through as if it
  were a newer measurement (`3734563`); an equal stamp is the same ping
  answered again, so only a stamp past the recorded one replaces the reading.
- `253475e` had the same shape one level up: the deadline concluded that
  nothing had come back without asking whether a question had been left
  standing. It carries the window it judges now -- the first ping sent since
  it was armed -- and a window whose pings never had a whole interval to be
  answered in is dropped for a fresh one instead of judged.
- `8bbc9eb` read that window's age off the wall clock while the deadline that
  expires is the monotonic one, so an adjusted wall clock decided whether the
  window was young. The window is an elapsed timer now.
- `8cad71f` is the form that reads a value beside its neighbours: one field
  was cleared where the fields it is read alongside were cleared at every
  departure, and that was harmless only because nothing said so. Every
  departure clears all of them now, and the comments that counted them name
  them instead.
- `4452150` and `f510350` found their timers by shape -- the one timer that
  was not single-shot, the last one whose name was not the silence deadline.
  Each was an assertion about every timer the class owned, written at the one
  place a reader changes one of them, and each would have gone on finding
  something the day a second timer appeared. Each of those timers is named and
  asked for by name now.
- `a91ddbf` and `b2bb62e` bounded a wait by how long the case had run, and
  reported the match as one that had stopped asking when that clock ran out.
  The case's own clock says nothing about the match; the deadline bounds
  silence now, and every ask clears it.
- `27a1cb0` read an answer with whatever was buffered, so the bound was the
  point at which the program gave up rather than one it held to while the
  answer arrived, and the verdict on every answer past it called it one that
  never ended. Each read takes no more than what is left of the bound, and
  the reason reports what had arrived instead.
- The section above on test stand-ins covers one half of this -- a stand-in
  that behaves differently on another platform. This one covers the reading
  itself, in production code as much as in a test.
