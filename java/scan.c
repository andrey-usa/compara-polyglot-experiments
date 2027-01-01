// The hot loop of java/RowsC.java: the C program's, called from Java's threads.
#define main unused_main
#include "../c/rows.c"
#undef main

void rows_open(const char *path) {
  struct stat st;
  if ((file = open(path, O_RDONLY)) < 0 || fstat(file, &st)) fail(path);
  size = st.st_size;
  huge_pages = st.st_blksize >= HUGE;
}
// Reads units of the file until none is left. out: how many names, where the slots start, their offsets, their totals, the long names.
void rows_scan(u64 *out) {
  Table *t = calloc(1, sizeof *t);
  work(t);
  out[0] = t->n, out[1] = (u64)t->base, out[2] = (u64)t->used, out[3] = (u64)t->totals, out[4] = (u64)t->longs;
}
void rows_exit(void) { _exit(0); } // leaves the memory to the kernel
