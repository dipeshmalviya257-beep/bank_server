CC     = gcc
CFLAGS = -Wall -Wextra -O2

ifeq ($(OS),Windows_NT)
  LIBS = -lws2_32
  EXE  = bank.exe
else
  LIBS =
  EXE  = bank
endif

$(EXE): src/bank_server.c
	$(CC) $(CFLAGS) -o $(EXE) src/bank_server.c $(LIBS)

run: $(EXE)
	./$(EXE)

clean:
	rm -f bank bank.exe bank.dat
