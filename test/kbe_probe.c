// Probe of the software handle fault path. Marks each object for a fault,
// then touches the objects in one pattern (argv[1]) and prints a checksum.
// Count the faults with a breakpoint on alaska.HF.
//   array:  one load from each object
//   list:   one load from each object, through the next pointers
//   hot:    REPEAT loads and stores to one object, marked again in the loop
//   atomic: one atomic add to each object
//   cas:    one compare and swap on each object

#include <alaska.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define N 1000
#define REPEAT 100

struct node {
  long value;
  struct node *next;
};

static struct node *nodes[N];

static void mark_all(void) {
  for (int i = 0; i < N; i++)
    alaska_ctl(ALASKA_CTL_MARK_FOR_FAULT, (uint64_t)nodes[i]);
}

// One load from each object.
__attribute__((noinline)) static long walk_array(void) {
  long sum = 0;
  for (int i = 0; i < N; i++) sum += nodes[i]->value;
  return sum;
}

// One load from each object, through the next pointers.
__attribute__((noinline)) static long walk_list(struct node *n) {
  long sum = 0;
  for (; n; n = n->next) sum += n->value;
  return sum;
}

// REPEAT loads and stores to one object, with a mark in the loop.
__attribute__((noinline)) static long hot_object(struct node *n) {
  long sum = 0;
  for (int k = 0; k < REPEAT; k++) {
    sum += n->value;
    n->value++;
    if (k == REPEAT / 2) alaska_ctl(ALASKA_CTL_MARK_FOR_FAULT, (uint64_t)n);
  }
  return sum;
}

// One atomic add to each object.
__attribute__((noinline)) static long atomic_add(void) {
  long sum = 0;
  for (int i = 0; i < N; i++) sum += __atomic_fetch_add(&nodes[i]->value, 1, __ATOMIC_SEQ_CST);
  return sum;
}

// One compare and swap on each object.
__attribute__((noinline)) static long cas(void) {
  long sum = 0;
  for (int i = 0; i < N; i++) {
    long expected = i;
    sum += __atomic_compare_exchange_n(&nodes[i]->value, &expected, i + 1, 0, __ATOMIC_SEQ_CST,
                                       __ATOMIC_SEQ_CST);
    sum += nodes[i]->value;
  }
  return sum;
}

int main(int argc, char **argv) {
  const char *pattern = argc > 1 ? argv[1] : "array";
  for (int i = 0; i < N; i++) {
    nodes[i] = malloc(sizeof(struct node));
    nodes[i]->value = i;
    nodes[i]->next = NULL;
    if (i > 0) nodes[i - 1]->next = nodes[i];
  }

  mark_all();
  long sum;
  if (!strcmp(pattern, "array")) sum = walk_array();
  else if (!strcmp(pattern, "list")) sum = walk_list(nodes[0]);
  else if (!strcmp(pattern, "hot")) sum = hot_object(nodes[0]);
  else if (!strcmp(pattern, "atomic")) sum = atomic_add();
  else if (!strcmp(pattern, "cas")) sum = cas();
  else return 2;
  printf("%s %ld\n", pattern, sum);
  return 0;
}
