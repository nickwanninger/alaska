// End-to-end test of the handle fault emulation (ALASKA_KBE). Allocates N
// nodes of 24 bytes (size class 32) in HID order, links them for a pattern
// (argv[1]), walks the pattern PASSES times, and prints a checksum. See
// kbe_probe.sh for the expected fault counts.
//
// Each node gets its links while it is allocated, before the budget can
// evict it, so the setup itself does not fault. (A node linked after its
// eviction faults while it has no pointers yet, and a reachability strategy
// then makes a cohort of one.)
//
//   array  no pointers; each node through the global array, in allocation order
//   list   node i points to node i + 1; walked in allocation order
//   tree   a binary tree in heap order (node i has children 2i+1 and 2i+2),
//          walked depth first: the walk order is not the allocation order
//   graph  two edges per node to pseudo-random older nodes (fixed seed), and
//          node 0 to the last node, so there are cycles; the walk takes N
//          steps from the last node, following a, a, b

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define N 4096
#define PASSES 3

struct node {
  long value;
  struct node *a, *b;
};

static struct node *nodes[N];

static long walk_tree(struct node *n) {
  if (n == NULL) return 0;
  return n->value + walk_tree(n->a) + walk_tree(n->b);
}

int main(int argc, char **argv) {
  const char *pattern = argc > 1 ? argv[1] : "array";
  int list = !strcmp(pattern, "list"), tree = !strcmp(pattern, "tree");
  int graph = !strcmp(pattern, "graph");
  if (!list && !tree && !graph && strcmp(pattern, "array")) return 2;

  unsigned seed = 12345;
  for (int i = 0; i < N; i++) {
    struct node *n = malloc(sizeof(struct node));
    nodes[i] = n;
    n->value = i;
    n->a = n->b = NULL;
    if (list && i > 0) nodes[i - 1]->a = n;
    if (tree && i > 0) {
      struct node *parent = nodes[(i - 1) / 2];
      if (i % 2) parent->a = n;
      else parent->b = n;
    }
    if (graph) {
      seed = seed * 1103515245 + 12345;
      n->a = nodes[(seed >> 8) % (i + 1)];
      seed = seed * 1103515245 + 12345;
      n->b = nodes[(seed >> 8) % (i + 1)];
    }
  }
  if (graph) nodes[0]->a = nodes[N - 1];

  long sum = 0;
  for (int p = 0; p < PASSES; p++) {
    if (list) {
      for (struct node *n = nodes[0]; n; n = n->a) sum += n->value;
    } else if (tree) {
      sum += walk_tree(nodes[0]);
    } else if (graph) {
      struct node *n = nodes[N - 1];
      for (int s = 0; s < N; s++) {
        sum += n->value;
        n = s % 3 == 2 ? n->b : n->a;
      }
    } else {
      for (int i = 0; i < N; i++) sum += nodes[i]->value;
    }
  }

  printf("%s %ld\n", pattern, sum);
  return 0;
}
