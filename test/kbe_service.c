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
//   graph  pseudo-random edges (fixed seed) between nodes at most WINDOW
//          allocations apart: a new node points (a) to an older node, and an
//          older node gets an edge (b) to the new node; the last node points
//          to node 0, so there are cycles. The walk is depth first from the
//          last node (a before b) and visits each reachable node once per pass
//   sizes  even nodes are 24 bytes, odd nodes 48 bytes (two size classes);
//          the walk visits the even nodes, then the odd nodes
//   sites  even and odd nodes come from two allocation functions (two
//          sites), same size; the walk visits the even, then the odd nodes

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define N 4096
#define PASSES 3
// Graph edges join nodes at most WINDOW allocations apart, so the setup only
// writes nodes that the budgets of kbe_probe.sh keep resident.
#define WINDOW 2048

struct node {
  long value;
  struct node *a, *b;
};

// A node in the 48-byte size class.
struct big_node {
  struct node node;
  long pad[3];
};

static struct node *nodes[N];

__attribute__((noinline)) static struct node *alloc_even(void) {
  return malloc(sizeof(struct node));
}

__attribute__((noinline)) static struct node *alloc_odd(void) {
  return malloc(sizeof(struct node));
}

// Graph walk state: the pass that last visited each node (by value), and a stack.
static int graph_seen[N];
static struct node *graph_stack[2 * N + 1];

static long walk_graph(int pass) {
  long sum = 0;
  int top = 0;
  graph_stack[top++] = nodes[N - 1];
  while (top > 0) {
    struct node *n = graph_stack[--top];
    if (graph_seen[n->value] == pass + 1) continue;
    graph_seen[n->value] = pass + 1;
    sum += n->value;
    if (n->b) graph_stack[top++] = n->b;
    if (n->a) graph_stack[top++] = n->a;
  }
  return sum;
}

static long walk_tree(struct node *n) {
  if (n == NULL) return 0;
  return n->value + walk_tree(n->a) + walk_tree(n->b);
}

int main(int argc, char **argv) {
  const char *pattern = argc > 1 ? argv[1] : "array";
  int list = !strcmp(pattern, "list"), tree = !strcmp(pattern, "tree");
  int graph = !strcmp(pattern, "graph");
  int sizes = !strcmp(pattern, "sizes"), sites = !strcmp(pattern, "sites");
  if (!list && !tree && !graph && !sizes && !sites && strcmp(pattern, "array")) return 2;

  unsigned seed = 12345;
  for (int i = 0; i < N; i++) {
    struct node *n;
    if (sizes && i % 2) n = malloc(sizeof(struct big_node));
    else if (sites) n = i % 2 ? alloc_odd() : alloc_even();
    else n = malloc(sizeof(struct node));
    nodes[i] = n;
    n->value = i;
    n->a = n->b = NULL;
    if (list && i > 0) nodes[i - 1]->a = n;
    if (tree && i > 0) {
      struct node *parent = nodes[(i - 1) / 2];
      if (i % 2) parent->a = n;
      else parent->b = n;
    }
    if (graph && i > 0) {
      int span = i < WINDOW ? i : WINDOW;
      seed = seed * 1103515245 + 12345;
      n->a = nodes[i - 1 - (int)((seed >> 8) % span)];
      seed = seed * 1103515245 + 12345;
      nodes[i - 1 - (int)((seed >> 8) % span)]->b = n;
    }
  }
  if (graph) nodes[N - 1]->b = nodes[0];

  long sum = 0;
  for (int p = 0; p < PASSES; p++) {
    // The walks only read memory: without this barrier, the compiler can do
    // one walk for all passes.
    __asm__ volatile("" ::: "memory");
    if (list) {
      for (struct node *n = nodes[0]; n; n = n->a) sum += n->value;
    } else if (tree) {
      sum += walk_tree(nodes[0]);
    } else if (graph) {
      sum += walk_graph(p);
    } else if (sizes || sites) {
      for (int i = 0; i < N; i += 2) sum += nodes[i]->value;
      for (int i = 1; i < N; i += 2) sum += nodes[i]->value;
    } else {
      for (int i = 0; i < N; i++) sum += nodes[i]->value;
    }
  }

  printf("%s %ld\n", pattern, sum);
  return 0;
}
