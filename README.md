# Ghoti.io Defiant Storage SQL

The part that Defiant's SQL databases have in common. It designs the tables,
writes every SQL statement and turns queries into SQL, so that supporting a new
database means describing it, not starting over.

**You only need this to add a database.** To store data, use
[Defiant Storage SQLite](https://github.com/Ghoti-io/defiant-storage-sqlite) or
[Defiant Storage Postgres](https://github.com/Ghoti-io/defiant-storage-postgres),
which are both built on it. It never connects to a database itself.

It is written in C17, works from C++, and is part of the
[Ghoti.io suite](https://github.com/Ghoti-io/suite).

> **Early development.** Do not use Defiant for anything real yet. Its API and
> the way it stores data can still change.

## A first look

Supporting a database takes two things:

- a **dialect**: a struct that says how the database quotes names, what it calls
  its column types, how it starts a transaction, and so on
- an **executor**: a few functions that open a connection and run a statement

This program, `dialect.c`, describes SQLite and checks that nothing is missing:

```c
#include <ghoti.io/defiant-storage-sql/defiant-storage-sql.h>
#include <stdio.h>

int main(void) {
  // How SQLite says the things that databases say differently.
  GDEFSSQL_Dialect dialect = {
      .size = sizeof dialect,
      .name = "sqlite",
      .quote_open = "\"",
      .quote_close = "\"",
      .placeholder = "?",
      .type_names = {
          [GDEFSSQL_COL_ID] = "INTEGER",
          [GDEFSSQL_COL_INTEGER] = "INTEGER",
          [GDEFSSQL_COL_DECIMAL] = "INTEGER",
          [GDEFSSQL_COL_FLOAT] = "REAL",
          [GDEFSSQL_COL_BOOLEAN] = "INTEGER",
          [GDEFSSQL_COL_DATE] = "INTEGER",
          [GDEFSSQL_COL_DATETIME] = "INTEGER",
          [GDEFSSQL_COL_TEXT] = "TEXT",
          [GDEFSSQL_COL_REFERENCE] = "TEXT",
          [GDEFSSQL_COL_BYTES] = "BLOB",
      },
      .upsert = GDEFSSQL_UPSERT_ON_CONFLICT,
      .returning = 1,
      .nulls_low = 1,
      .ddl_transactional = 1,
      .max_identifier = 63,
      .max_binds = 32766,
      .max_columns = 2000,
      .begin_read = "BEGIN",
      .begin_write = "BEGIN IMMEDIATE",
      .commit = "COMMIT",
      .rollback = "ROLLBACK",
  };

  if (gdefssql_dialect_check(&dialect) != GDEFSSQL_OK) {
    fprintf(stderr, "the dialect is incomplete\n");
    return 1;
  }
  printf("the %s dialect is complete\n", dialect.name);
  return 0;
}
```

It prints `the sqlite dialect is complete`.

With an executor as well, `gdefssql_model_backend()` gives you a finished storage
backend to pass to `gdefstor_store_open()`. The
[SQLite library](https://github.com/Ghoti-io/defiant-storage-sqlite/blob/master/src/model.c)
is a complete example of both.

## How the Defiant libraries fit together

Defiant is a self-hosted framework: software for building websites and
applications that you run on your own server. It looks after accounts,
permissions, content with its full history, page templates and add-on modules.
One installation can hold several separate sites, and keeps their data apart. The
web is its first front end.

It is split into libraries, each building on the ones below it:

| If you want to... | Start with |
| --- | --- |
| Run a Defiant site, or see what it does | [Defiant Web](https://github.com/Ghoti-io/defiant-web) |
| Work with accounts, permissions, content and templates from C | [Defiant Core](https://github.com/Ghoti-io/defiant-core) |
| Store content with its history, without the rest of the framework | [Defiant Storage](https://github.com/Ghoti-io/defiant-storage), plus one of the next three |
| ...in memory, for tests | [Defiant Storage Memory](https://github.com/Ghoti-io/defiant-storage-memory) |
| ...in SQLite files | [Defiant Storage SQLite](https://github.com/Ghoti-io/defiant-storage-sqlite) |
| ...in PostgreSQL | [Defiant Storage Postgres](https://github.com/Ghoti-io/defiant-storage-postgres) |
| Add support for another SQL database | [Defiant Storage SQL](https://github.com/Ghoti-io/defiant-storage-sql) |
| Check that a page does not reveal internal ids | [Defiant Test](https://github.com/Ghoti-io/defiant-test) |

[Vendor SQLite](https://github.com/Ghoti-io/vendor-sqlite) is SQLite itself, packaged to build with the
rest. If you are new here, start with Defiant Web.

## Get it

Defiant Storage SQL comes with the Ghoti.io suite. Follow the
[suite's instructions](https://github.com/Ghoti-io/suite) to build and install
the libraries, then compile your program with:

```bash
cc -o dialect dialect.c $(pkg-config --cflags --libs ghoti.io-defiant-storage-sql-0)
```

The suite's "Use a library in your program" section covers the setup this
command needs.

## What's in the box

| I want to... | Header |
| --- | --- |
| Describe a database | [`dialect.h`](include/ghoti.io/defiant-storage-sql/dialect.h) |
| Run statements on it | [`executor.h`](include/ghoti.io/defiant-storage-sql/executor.h) |
| Turn the two into a storage backend | [`backend.h`](include/ghoti.io/defiant-storage-sql/backend.h) |
| Turn them into a store for encryption keys | [`keystore.h`](include/ghoti.io/defiant-storage-sql/keystore.h) |
| Look at the SQL a query becomes | [`compile.h`](include/ghoti.io/defiant-storage-sql/compile.h) |

## Good to know

- **Your data never becomes SQL text.** Every value is a bound parameter, and every
  table and column has a generated name.
- **The database must be able to undo table changes in a transaction.** SQLite and
  PostgreSQL can. MySQL cannot, so its dialect is refused for now.
- **Queries are exact or refused.** One that cannot be written exactly returns an
  error, never a slightly different answer.
- **The dialect's strings are not copied.** They have to outlive the backend.
- **The backend takes over the executor** when `gdefssql_model_backend()` succeeds,
  and destroys it at the end. If the call fails, the executor is still yours.

## Learn more

[The SQL layer](documentation/sql.md) describes every table and statement, and
what a new database has to provide. For the full reference, run `make docs` and
open `docs/html/index.html`.

## Platforms and status

Defiant Storage SQL has not had its first release, so its API and its table layout
can still change. SQLite and PostgreSQL are the two databases built on it so far.

| Platform | State |
| --- | --- |
| Linux | The main platform |
| Windows | Cross-built with MinGW and tested under Wine, not on Windows itself |
| macOS | Not tested |

## Working on Defiant Storage SQL

It needs only [Defiant Storage](https://github.com/Ghoti-io/defiant-storage). The suite installs it for you. The
tests also need [GoogleTest](https://github.com/google/googletest).

From the directory that holds `suite/` and `libs/`, after a local install:

```bash
export PKG_CONFIG_PATH="$PWD/.local/share/pkgconfig"
make -C libs/defiant-storage-sql test PREFIX="$PWD/.local"
```

| Command | What it does |
| --- | --- |
| `make test` | Runs the tests and the other checks |
| `make check-sql` | Plants mistakes in the code and checks that the tests catch them |
| `make test-asan` | Runs the tests with memory and undefined-behavior checks |
| `make test-valgrind` | Runs the tests under Valgrind (Linux only) |
| `make docs` | Builds the reference manual |

The tests need no database. They run against a small, strict SQL engine of their
own, in `tests/`.

## License

LGPL-3.0-only. See [COPYING.LESSER](COPYING.LESSER), and [COPYING](COPYING) for
the GPL text it builds on.

Contributions are not being accepted at this time.
[CONTRIBUTING.md](CONTRIBUTING.md) says what helps instead.
