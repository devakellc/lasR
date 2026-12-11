#include <stdarg.h>
#include <stdio.h>
#include "openmp.h"

#ifdef USING_R
#define R_NO_REMAP 1
#include <R_ext/Print.h>
#include <R_ext/Error.h>

#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#define MESSAGELVL 0
#define WARNINGLVL 1
#define ERRORLVL 2

// Global vector to store messages
std::vector<std::pair<int, std::string>> message_queue;

// Guards message_queue. A standard mutex rather than an OpenMP critical section: a critical
// section is compiled out of a build without OpenMP (the default toolchain on macOS), and lasR
// has threads in every build that are not OpenMP threads (the std::thread workers of the EPT
// reader, see EPTio.cpp). Never held across a call into R: see print_batch().
static std::mutex queue_mutex;

// Thread id captured at library load = the main R thread. Used to decide who
// may touch R's C API (Rprintf/REprintf). omp_get_thread_num() is unsafe for
// this check: it returns 0 for std::async / background threads that are not in
// any OpenMP team, which would let them call into R off the main thread.
static const std::thread::id g_main_thread_id = std::this_thread::get_id();

// The messages the main thread took out of message_queue to hand them to R, and
// how many of them R has printed. Only the main R thread touches these two, so
// they need no lock. They are globals rather than locals of the drain because
// the calls into R can longjmp (see print_batch()): a longjmp runs no
// destructor, so a local vector would be leaked together with the messages R
// had not printed yet. Left here, those are printed first by the next drain.
static std::vector<std::pair<int, std::string>> main_thread_batch;
static size_t main_thread_batch_printed = 0;

// Move the queue to the batch of the main thread, behind what an interrupted
// drain may have left there. Called by the main thread only, with queue_mutex
// held. Does not call into R.
static void take_queue()
{
  if (main_thread_batch.empty())
  {
    main_thread_batch.swap(message_queue);
  }
  else
  {
    for (auto &message : message_queue)
      main_thread_batch.push_back(std::move(message));
    message_queue.clear();
  }
}

// Hand the batch to R. Called by the main R thread only and with NO lock held:
// Rprintf runs R_CheckUserInterrupt() every 100 calls, which longjmps to the
// top level on Ctrl-C or on an expired setTimeLimit(), and writing to a sink()
// connection can raise an R error. A jump with queue_mutex held
// would leave it locked: the next message from any thread would block
// forever. Nothing that is live across the calls into R owns memory, so a jump
// leaks nothing.
static void print_batch()
{
  while (main_thread_batch_printed < main_thread_batch.size())
  {
    const std::pair<int, std::string> &message = main_thread_batch[main_thread_batch_printed];

    switch (message.first)
    {
    case MESSAGELVL:
      Rprintf("%s", message.second.c_str());
      break;
    case WARNINGLVL:
      REprintf("\033[38;5;208mWARNING: %s\033[0m", message.second.c_str());
      break;
    case ERRORLVL:
      REprintf("ERROR: %s", message.second.c_str());
      break;
    default:
      REprintf("%s", message.second.c_str());
    break;
    }

    // Counted once R returned: a message R jumped out of is printed again by
    // the next drain instead of being lost
    main_thread_batch_printed++;
  }

  main_thread_batch.clear();
  main_thread_batch_printed = 0;
}

// Function to add a message to the queue
void thread_safe_print(int level, const char *buffer)
{
  // A SINGLE lock guards the queue, so it is never mutated concurrently.
  // Previously push used critical(queue_mutex) and drain used critical(Rprint)
  // -- two different locks on the same std::vector -- so a worker's push_back
  // could run concurrently with the main thread's clear()/iterate, corrupting
  // the heap under load (segfault / double free observed on large concurrent
  // EPT reads). Only the main R thread drains the queue (i.e. touches R's C
  // API): it takes the queued messages under the lock and prints them once the
  // lock is released.
  const bool is_main = std::this_thread::get_id() == g_main_thread_id;

  {
    std::lock_guard<std::mutex> lock(queue_mutex);
    message_queue.push_back({level, buffer});
    if (is_main) take_queue();
  }

  if (is_main) print_batch();
}

// Print what the other threads queued. Does nothing off the main R thread.
void flush_messages()
{
  if (std::this_thread::get_id() != g_main_thread_id) return;

  {
    std::lock_guard<std::mutex> lock(queue_mutex);
    take_queue();
  }

  print_batch();
}

// Print function that multiple threads can call
void print(const char *format, ...)
{
  va_list args;
  va_start(args, format);
  char buffer[1024];
  vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);

  thread_safe_print(MESSAGELVL, buffer);
}

void warning(const char *format, ...)
{
  va_list args;
  va_start(args, format);
  char buffer[1024];
  vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);

  thread_safe_print(WARNINGLVL, buffer);
}

void eprint(const char *format, ...)
{
  va_list args;
  va_start(args, format);
  char buffer[1024];
  vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);

  thread_safe_print(ERRORLVL, buffer);
}

#else

void print(const char *format, ...)
{
  va_list args;
  va_start(args, format);

  char buffer[1024];
  vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);

  printf("%s", buffer); // Print formatted string
}

void eprint(const char *format, ...)
{
  va_list args;
  va_start(args, format);

  char buffer[1024];
  vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);

  fprintf(stderr, "ERROR: %s", buffer); // Print formatted string
}

void warning(const char *format, ...)
{
  va_list args;
  va_start(args, format);

  char buffer[1024];
  vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);

  fprintf(stderr, "\033[38;5;208mWARNING: %s\033[0m", buffer); // Print formatted string
}

// Nothing is queued without R: print(), eprint() and warning() write directly
void flush_messages()
{
}

#endif

void log(FILE *fp, bool verbose, const char *format, ...)
{
  va_list args;
  va_start(args, format);

  char buffer[1024];
  vsnprintf(buffer, sizeof(buffer), format, args);

  // Print to console if verbose
  if (verbose) {
    print("%s", buffer);
  }

  // Append to file safely
  #pragma omp critical
  {
    if (fp != NULL) {
      fprintf(fp, "%s", buffer);
      fflush(fp);
    }
  }

  va_end(args);
}