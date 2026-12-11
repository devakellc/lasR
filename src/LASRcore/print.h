#ifndef PRINT_H
#define PRINT_H

#include <stdio.h>

// Thread safe prints that are using Rprintf and REprintf if compiled with R
void print(const char *format, ...);
void eprint(const char *format, ...);
void warning(const char *format, ...);
void log(FILE *fp, bool verbose, const char *format, ...);

// With R, a message of a thread that is not the main R thread is only queued: the main thread prints
// the queue each time it prints a message of its own. flush_messages() prints what is queued without
// a message: call it on the main thread once the worker threads are done. No-op off the main thread.
void flush_messages();

#endif