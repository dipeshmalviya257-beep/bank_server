# Bank Management System (C + local web)

The whole backend is written in C: a small HTTP server on POSIX sockets, a JSON API,
and binary file storage. The browser UI is one HTML file served by the C program.

## Run

**Windows:** extract the zip to a normal folder (e.g. Desktop), then double-click `run.bat`.
It builds `bank.exe` (needs a free C compiler, see below) and opens http://localhost:8080 for you.
Keep the black window open while you use the site.

**Linux / macOS:**

    make
    ./bank            # or ./bank 9000 for another port

Then open http://localhost:8080. Do NOT double-click `web/index.html` - the page only works
when served by the C program (otherwise you get "Failed to fetch").

No compiler on Windows? In Command Prompt run `winget install BrechtSanders.WinLibs.POSIX.UCRT`,
reopen the window, and double-click `run.bat` again. (MSYS2 or Visual Studio Build Tools also work.)
Manual build: `gcc -O2 -o bank.exe src\bank_server.c -lws2_32`

## Features
- Open savings / current accounts (4-digit PIN, min opening deposit 500)
- Deposit, withdraw (PIN), transfer between accounts (PIN of source)
- Close account (PIN, balance must be zero)
- Monthly interest button: 4% p.a. on savings accounts
- Transaction history, filterable per account
- 6 colour themes (Ocean, Emerald, Sunset, Royal, Rose, Midnight) - pick from the top bar; add your own in the CSS at the top of web/index.html
- Data saved to `bank.dat` after every change; delete it to reset

## Layout
    src/bank_server.c   server, API handlers, persistence
    web/index.html      front end (served at /)
    run.bat             one-click launcher for Windows
    Makefile

## API
| Method | Path | Form fields |
|---|---|---|
| GET  | /api/accounts | |
| GET  | /api/transactions?acc=ID | acc optional |
| POST | /api/create | name, type, pin, deposit |
| POST | /api/deposit | acc, amount |
| POST | /api/withdraw | acc, pin, amount |
| POST | /api/transfer | from, to, pin, amount |
| POST | /api/close | acc, pin |
| POST | /api/interest | |

Amounts are stored as integer paise (no floating-point money errors).

## Notes
Educational project: PINs use a salted djb2 hash (not production-grade), the server
handles one request at a time, and there is no TLS. Keep it on localhost.
