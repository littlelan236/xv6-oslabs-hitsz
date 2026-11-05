// Buffer cache.
//
// The buffer cache is a set of buf structures holding cached copies of
// disk block contents.  Caching disk blocks in memory reduces the number
// of disk reads and also provides a synchronization point for disk blocks
// used by multiple processes.
//
// Interface:
// * To get a buffer for a particular disk block, call bread.
// * After changing buffer data, call bwrite to write it to disk.
// * When done with the buffer, call brelse.
// * Do not use the buffer after calling brelse.
// * Only one process at a time can use a buffer,
//     so do not keep them longer than necessary.

#include "types.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"
#include "buf.h"

// Buffers are split into hash buckets by block number.  A buffer belongs
// to exactly one bucket, and every (dev, blockno) has at most one buffer.
#define NBUCKET 13

struct bcache_bucket {
  struct spinlock lock;
  struct buf head;  // doubly linked list of buffers in this bucket
};

struct {
  // Serializes misses and buffer replacement.  Hits only need the
  // bucket lock, so this lock is not on the common read path.
  struct spinlock lock;

  struct buf buf[NBUF];

  // Logical time used to implement LRU replacement.  Indexed by the
  // position of a buf in bcache.buf; this avoids changing struct buf.
  uint lastuse[NBUF];
  uint clock;

  struct bcache_bucket bucket[NBUCKET];
} bcache;

static int
blockhash(uint blockno)
{
  return blockno % NBUCKET;
}

// Insert b at the front of bucket h's list.  Caller holds the bucket lock.
static void
binsert(int h, struct buf *b)
{
  struct buf *head = &bcache.bucket[h].head;
  b->next = head->next;
  b->prev = head;
  head->next->prev = b;
  head->next = b;
}

// Remove b from its bucket list.  Caller holds the bucket lock.
static void
bremove(struct buf *b)
{
  b->prev->next = b->next;
  b->next->prev = b->prev;
  b->prev = b->next = 0;
}

static uint
nexttime(void)
{
  return __sync_fetch_and_add(&bcache.clock, 1);
}

void
binit(void)
{
  struct buf *b;

  initlock(&bcache.lock, "bcache");
  for(int i = 0; i < NBUCKET; i++) {
    initlock(&bcache.bucket[i].lock, "bcache");
    bcache.bucket[i].head.prev = &bcache.bucket[i].head;
    bcache.bucket[i].head.next = &bcache.bucket[i].head;
  }

  for(b = bcache.buf; b < bcache.buf + NBUF; b++) {
    initsleeplock(&b->lock, "buffer");
    b->refcnt = 0;
    b->dev = 0;
    b->blockno = 0;
    bcache.lastuse[b - bcache.buf] = 0;
    binsert(0, b);  // block 0 hashes to bucket 0
  }
}

// Look through the buffer cache for block on device dev.
// If not found, allocate a buffer.
// In either case, return locked buffer.
static struct buf*
bget(uint dev, uint blockno)
{
  struct buf *b;
  int h = blockhash(blockno);

  // Fast path: look only in the bucket for this block.
  acquire(&bcache.bucket[h].lock);
  for(b = bcache.bucket[h].head.next; b != &bcache.bucket[h].head; b = b->next) {
    if(b->dev == dev && b->blockno == blockno) {
      b->refcnt++;
      bcache.lastuse[b - bcache.buf] = nexttime();
      release(&bcache.bucket[h].lock);
      acquiresleep(&b->lock);
      return b;
    }
  }
  release(&bcache.bucket[h].lock);

  // Slow path: serialize misses so that two CPUs cannot install two
  // copies of the same block.
  acquire(&bcache.lock);

  // Someone may have inserted the block while we waited for the lock.
  acquire(&bcache.bucket[h].lock);
  for(b = bcache.bucket[h].head.next; b != &bcache.bucket[h].head; b = b->next) {
    if(b->dev == dev && b->blockno == blockno) {
      b->refcnt++;
      bcache.lastuse[b - bcache.buf] = nexttime();
      release(&bcache.bucket[h].lock);
      release(&bcache.lock);
      acquiresleep(&b->lock);
      return b;
    }
  }
  release(&bcache.bucket[h].lock);

  // Recycle the least recently used unreferenced buffer.  Only one
  // bucket lock is held at a time.  If a hit races with this scan and
  // raises refcnt, restart the search.
  for(;;) {
    struct buf *victim = 0;
    int vh = -1;
    uint oldest = ~0U;

    for(int i = 0; i < NBUCKET; i++) {
      acquire(&bcache.bucket[i].lock);
      for(b = bcache.bucket[i].head.next; b != &bcache.bucket[i].head; b = b->next) {
        if(b->refcnt == 0 && bcache.lastuse[b - bcache.buf] <= oldest) {
          oldest = bcache.lastuse[b - bcache.buf];
          victim = b;
          vh = i;
        }
      }
      release(&bcache.bucket[i].lock);
    }

    if(victim == 0)
      panic("bget: no buffers");

    acquire(&bcache.bucket[vh].lock);
    if(victim->refcnt != 0) {
      // A concurrent hit got this buffer; choose another one.
      release(&bcache.bucket[vh].lock);
      continue;
    }
    bremove(victim);
    release(&bcache.bucket[vh].lock);

    acquire(&bcache.bucket[h].lock);
    victim->dev = dev;
    victim->blockno = blockno;
    victim->valid = 0;
    victim->refcnt = 1;
    bcache.lastuse[victim - bcache.buf] = nexttime();
    binsert(h, victim);
    release(&bcache.bucket[h].lock);

    release(&bcache.lock);
    acquiresleep(&victim->lock);
    return victim;
  }
}

// Return a locked buf with the contents of the indicated block.
struct buf*
bread(uint dev, uint blockno)
{
  struct buf *b;

  b = bget(dev, blockno);
  if(!b->valid) {
    virtio_disk_rw(b, 0);
    b->valid = 1;
  }
  return b;
}

// Write b's contents to disk.  Must be locked.
void
bwrite(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
}

// Release a locked buffer.
void
brelse(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  int h = blockhash(b->blockno);
  acquire(&bcache.bucket[h].lock);
  b->refcnt--;
  bcache.lastuse[b - bcache.buf] = nexttime();
  release(&bcache.bucket[h].lock);
}

void
bpin(struct buf *b)
{
  int h = blockhash(b->blockno);
  acquire(&bcache.bucket[h].lock);
  b->refcnt++;
  release(&bcache.bucket[h].lock);
}

void
bunpin(struct buf *b)
{
  int h = blockhash(b->blockno);
  acquire(&bcache.bucket[h].lock);
  b->refcnt--;
  release(&bcache.bucket[h].lock);
}
