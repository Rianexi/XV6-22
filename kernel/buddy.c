#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"
#include "list.h"

// Buddy allocator

static int nsizes; // число классов размеров

#define LEAF_SIZE   16                        // The smallest block size
#define MAXSIZE     (nsizes - 1)              // индекс наибольшего класса
#define BLK_SIZE(k) ((1L << (k)) * LEAF_SIZE) // Size of block at size k
#define HEAP_SIZE   BLK_SIZE(MAXSIZE)
#define NBLK(k)     (1 << (MAXSIZE - k)) // Number of block at size k
#define ROUNDUP(n, sz)                                                         \
  (((((n) - 1) / (sz)) + 1) * (sz)) // Round up to the next multiple of sz

static struct list *free_lists;
// Бит пары равен 1, если свободен ровно один блок.
static char *split_bits;
static char *pair_bits;
static void *bd_base; // start address of memory managed by the buddy allocator
static struct spinlock lock;

// Return 1 if bit at position index in array is set to 1
int
bit_isset(char *array, int index)
{
  char b = array[index / 8];
  char m = (1 << (index % 8));
  return (b & m) == m;
}

// Set bit at position index in array to 1
void
bit_set(char *array, int index)
{
  char b = array[index / 8];
  char m = (1 << (index % 8));
  array[index / 8] = (b | m);
}

// Clear bit at position index in array
void
bit_clear(char *array, int index)
{
  char b = array[index / 8];
  char m = (1 << (index % 8));
  array[index / 8] = (b & ~m);
}

static int
bit_flip(char *array, int index)
{
  array[index / 8] ^= 1 << (index % 8);
  return bit_isset(array, index);
}

// Print a bit vector as a list of ranges of 1 bits
void
bd_print_vector(char *vector, int start, int len)
{
  int last, lb;

  last = 0;
  lb = 0;
  for (int b = 0; b < len; b++) {
    int bit = bit_isset(vector, start + b);
    if (last == bit)
      continue;
    if (last == 1)
      printk(" [%d, %d)", lb, b);
    lb = b;
    last = bit;
  }
  if (last == 1) {
    printk(" [%d, %d)", lb, len);
  }
  printk("\n");
}

// Print buddy's data structures
void
bd_print()
{
  for (int k = 0; k < nsizes; k++) {
    printk("size %d (blksz %ld nblk %d): free list: ", k, BLK_SIZE(k), NBLK(k));
    lst_print(&free_lists[k]);
    if (k < MAXSIZE) {
      printk("  pairs:");
      bd_print_vector(pair_bits, NBLK(k + 1), NBLK(k + 1));
    }
    if (k > 0) {
      printk("  split:");
      bd_print_vector(split_bits, NBLK(k), NBLK(k));
    }
  }
}

// What is the first k such that 2^k >= n?
int
firstk(uint64 n)
{
  int k = 0;
  uint64 size = LEAF_SIZE;

  while (size < n) {
    k++;
    size *= 2;
  }
  return k;
}

// Compute the block index for address p at size k
int
blk_index(int k, char *p)
{
  int n = p - (char *)bd_base;
  return n / BLK_SIZE(k);
}

// Корень — 1, потомки — 2*i и 2*i+1.
static int
node_index(int k, char *p)
{
  return NBLK(k) + blk_index(k, p);
}

// Convert a block index at size k back into an address
void *
addr(int k, int bi)
{
  int n = bi * BLK_SIZE(k);
  return (char *)bd_base + n;
}

// allocate nbytes, but malloc won't return anything smaller than LEAF_SIZE
void *
bd_malloc(uint64 nbytes)
{
  int fk, k;

  acquire(&lock);

  // Find a free block >= nbytes, starting with smallest k possible
  fk = firstk(nbytes);
  for (k = fk; k < nsizes; k++) {
    if (!lst_empty(&free_lists[k]))
      break;
  }
  if (k >= nsizes) { // No free blocks?
    release(&lock);
    return 0;
  }

  // Found a block; pop it and potentially split it.
  char *p = lst_pop(&free_lists[k]);
  if (k < MAXSIZE)
    bit_flip(pair_bits, node_index(k + 1, p));
  for (; k > fk; k--) {
    // split a block at size k and mark one half allocated at size k-1
    // and put the buddy on the free list at size k-1
    char *q = p + BLK_SIZE(k - 1); // p's buddy
    bit_set(split_bits, node_index(k, p));
    bit_flip(pair_bits, node_index(k, p));
    lst_push(&free_lists[k - 1], q);
  }
  release(&lock);

  return p;
}

// Find the size of the block that p points to.
int
size(char *p)
{
  for (int k = 0; k < MAXSIZE; k++) {
    if (bit_isset(split_bits, node_index(k + 1, p))) {
      return k;
    }
  }
  return MAXSIZE;
}

// Free memory pointed to by p, which was earlier allocated using
// bd_malloc.
void
bd_free(void *p)
{
  void *q;
  int k;

  acquire(&lock);
  for (k = size(p); k < MAXSIZE; k++) {
    int bi = blk_index(k, p);
    int buddy = (bi % 2 == 0) ? bi + 1 : bi - 1;
    int parent = node_index(k + 1, p);
    if (bit_flip(pair_bits, parent))
      break;  // Свободен только p.

    // Оба блока свободны, объединяем.
    q = addr(k, buddy);
    lst_remove(q); // remove buddy from free list
    if (buddy % 2 == 0) {
      p = q;
    }
    // at size k+1, mark that the merged buddy pair isn't split
    // anymore
    bit_clear(split_bits, parent);
  }
  lst_push(&free_lists[k], p);
  release(&lock);
}

// Compute the first block at size k that doesn't contain p
int
blk_index_next(int k, char *p)
{
  int n = (p - (char *)bd_base) / BLK_SIZE(k);
  if ((p - (char *)bd_base) % BLK_SIZE(k) != 0)
    n++;
  return n;
}

int
_log2(uint64 n)
{
  int k = 0;
  while (n > 1) {
    k++;
    n = n >> 1;
  }
  return k;
}

// Отметить блоки с резервом как разбитые.
void
bd_mark(void *start, void *stop)
{
  int bi, bj;

  if (((uint64)start % LEAF_SIZE != 0) || ((uint64)stop % LEAF_SIZE != 0))
    panic("bd_mark");

  for (int k = 1; k < nsizes; k++) {
    bi = blk_index(k, start);
    bj = blk_index_next(k, stop);
    for (; bi < bj; bi++)
      bit_set(split_bits, NBLK(k) + bi);
  }
}

// Добавить единственный свободный блок пары.
static int
bd_initfree_pair(int k, int bi, int left, int right)
{
  int buddy = bi ^ 1;
  int block_free = left <= bi && bi < right;
  int buddy_free = left <= buddy && buddy < right;
  if (block_free == buddy_free)
    return 0;

  char *p = addr(k, block_free ? bi : buddy);
  bit_set(pair_bits, node_index(k + 1, p));
  lst_push(&free_lists[k], p);
  return BLK_SIZE(k);
}

// Initialize the free lists for each size k.  For each size k, there
// are only two pairs that may have a buddy that should be on free list:
// bd_left and bd_right.
int
bd_initfree(void *bd_left, void *bd_right)
{
  int free = 0;

  for (int k = 0; k < MAXSIZE; k++) { // skip max size
    int left = blk_index_next(k, bd_left);
    int right = blk_index(k, bd_right);
    free += bd_initfree_pair(k, left, left, right);
    if (right / 2 <= left / 2)
      continue;
    free += bd_initfree_pair(k, right, left, right);
  }
  return free;
}

// Mark the range [bd_base,p) as allocated
void
bd_mark_data_structures(char *p, char *metadata)
{
  int meta = p - metadata;
  printk("bd: %d meta bytes for managing %ld bytes of memory\n", meta,
         BLK_SIZE(MAXSIZE));
  bd_mark(bd_base, p);
}

// Mark the range [end, HEAPSIZE) as allocated
int
bd_mark_unavailable(void *end)
{
  int unavailable = BLK_SIZE(MAXSIZE) - (end - bd_base);
  if (unavailable > 0)
    unavailable = ROUNDUP(unavailable, LEAF_SIZE);
  printk("bd: 0x%x bytes unavailable\n", unavailable);

  void *bd_end = bd_base + BLK_SIZE(MAXSIZE) - unavailable;
  bd_mark(bd_end, bd_base + BLK_SIZE(MAXSIZE));
  return unavailable;
}

// Initialize the buddy allocator: it manages memory from [base, end).
void
bd_init(void *base, void *end)
{
  char *metadata = (char *)ROUNDUP((uint64)base, LEAF_SIZE);
  char *p = metadata;
  initlock(&lock, "buddy");
  // Сетка выровнена по странице, метаданные идут за ядром.
  bd_base = (void *)PGROUNDDOWN((uint64)base);

  // Число классов размеров.
  uint64 span = (char *)end - (char *)bd_base;
  nsizes = _log2(span / LEAF_SIZE) + 1;
  if (span > BLK_SIZE(MAXSIZE)) {
    nsizes++; // round up to the next power of 2
  }

  printk("bd: memory sz is %ld bytes; allocate an size array of length %d\n",
         span, nsizes);

  free_lists = (struct list *)p;
  p += sizeof(*free_lists) * nsizes;
  for (int k = 0; k < nsizes; k++)
    lst_init(&free_lists[k]);

  // Внутренние узлы: от 1 до NBLK(0) - 1.
  int bytes = ROUNDUP(NBLK(0), 8) / 8;
  split_bits = p;
  pair_bits = p + bytes;
  memset(p, 0, 2 * bytes);
  p += 2 * bytes;
  p = (char *)ROUNDUP((uint64)p, LEAF_SIZE);

  // Зарезервировать ядро, метаданные и недоступную память.
  bd_mark_data_structures(p, metadata);
  int unavailable = bd_mark_unavailable(end);
  char *bd_end = bd_base + BLK_SIZE(MAXSIZE) - unavailable;

  // initialize free lists for each size k
  int free = bd_initfree(p, bd_end);

  // check if the amount that is free is what we expect
  if (free != bd_end - p) {
    printk("free %d %ld\n", free, bd_end - p);
    panic("bd_init: free mem");
  }
}
