// End-to-end test of the handle fault emulation (ALASKA_KBE). Allocates N
// objects of 16 bytes, then walks them PASSES times in allocation order and
// prints a checksum. Handles are allocated in HID order, so N objects fill
// about N / (HIDs per cohort) cohorts. With FIFO eviction and a budget smaller than that,
// each pass faults once per cohort. See kbe_probe.sh for the expected counts.

#include <stdio.h>
#include <stdlib.h>

#define N 4096
#define PASSES 3

struct object {
  long value;
  long pad;
};

static struct object *objects[N];

int main(void) {
  for (int i = 0; i < N; i++) {
    objects[i] = malloc(sizeof(struct object));
    objects[i]->value = i;
  }

  long sum = 0;
  for (int p = 0; p < PASSES; p++)
    for (int i = 0; i < N; i++) sum += objects[i]->value;

  printf("service %ld\n", sum);
  return 0;
}
