/*
 * gc.c
 * 
 * This file is part of the Oxford Oberon-2 compiler
 * Copyright (c) 2006--2016 J. M. Spivey
 * All rights reserved
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 * 3. The name of the author may not be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS;
 * OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
 * OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF
 * ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "obx.h"
#include <string.h>
#include <stdio.h>

/* We use 4096-byte pages whatever page size the host offers, but assume
   that the big block of storage we allocate is aligned on a PAGESIZE
   boundary. */

#define MB 1024*1024
#define MEMSIZE (255*MB)
#define INIT_HEAP (2*MB) /* Initial heap size */
#define HEAP_INCR (1*MB) /* Amount that heap grows */

#define PAGESIZE 4096
#define LOG_PAGESIZE 12

static mybool debug[256];	/* Debugging flags */
/* a - print addresses; 
   g - print [GC...];
   b - print chunks allocated; 
   c - print every allocation;
   d - general debugging; 
   l - trace low-level allocator; 
   m - print maps;  
   s - scribble on freed storage (obsolete);
   z - GC on each allocation */

/* Assertions are enabled in all programs if DEBUG is defined */
#ifdef DEBUG
static const char *assert_fmt = "*assertion %s failed on line %d of file %s";
#define ASSERT(p) \
     if (! (p)) panic(assert_fmt, #p, __LINE__, __FILE__);
#else
#define ASSERT(p)
#endif

/* Debugging messages are present only in 'obtrace'. */
#ifdef TRACE
#define DEBUG_PRINT(flag, ...) \
     if (debug[flag]) { printf(__VA_ARGS__); fflush(stdout); }
#else
#define DEBUG_PRINT(flags, ...)
#endif

/* [GC] message is always present. */
#define GC_TRACE(s) if (debug['g']) { printf("%s", s); fflush(stdout); }

/* There are three storage allocators: the lower one that deals in
   whole pages, the upper one that gets pages from the lower one and
   splits them into smaller objects, and a separate scratch allocator
   that is used for internal data structures of the heap, and for the
   program's symbol table.  Objects allocated in the scratch space are
   not garbage collected, but they don't need to follow the
   collector's layout rules.  All this can coexist with malloc(),
   which may well be used by stdio to allocate buffers. */

/* Terminology: a PAGE has a fixed size, probably 4k. A BLOCK is a
   contiguous area of one or more pages.  An OBJECT is a memory area
   allocated for a client. For each small size of object, there is a
   POOL of blocks that are split up by the upper-level allocator into
   objects of that size.  Large objects occupy an entire block of one
   or more pages.  We use compaction in each pool of small objects;
   large objects are not compacted, and never move. */

#define BYTES_PER_WORD 4
#define PAGE_WORDS (PAGESIZE / BYTES_PER_WORD)

#define round_down(x, n) ((x)/(n)*(n))
#define round_up(x, n)   round_down((x)+(n)-1, n)

/* Most of the manipulations here are done in terms of words, and to
   save brain cells, we assume a word has 32 bits; there are lots of
   constants that need changing if that is not true.  */

#ifdef HAVE_MMAP

#include <fcntl.h>
#include <sys/mman.h>

#ifdef MACOS

#define MAP_ANONYMOUS MAP_ANON
#define HINT (void *) 0x1000L
#define MMAP_FLAGS MAP_PRIVATE

#else

#define HINT NULL
#ifdef M64X32
#define MMAP_FLAGS MAP_PRIVATE|MAP_32BIT
#else
#define MMAP_FLAGS MAP_PRIVATE
#endif

#endif // MACOS

static void *grab_chunk(unsigned size) {
     void *p;
     static void *last_addr = HINT;

#ifdef MAP_ANONYMOUS
     p = mmap(last_addr, size, PROT_READ|PROT_WRITE, 
	      MMAP_FLAGS|MAP_ANONYMOUS, -1, 0);
#else
     static int zero_fd = -1;

     if (zero_fd < 0) {
	  zero_fd = open("/dev/zero", O_RDONLY);
	  if (zero_fd < 0) panic("couldn't open /dev/zero");
     }

     p = mmap(last_addr, size, PROT_READ|PROT_WRITE,
              MMAP_FLAGS, zero_fd, 0);
#endif

     if (p == MAP_FAILED) return NULL;

     if ((ptrtype) p % PAGESIZE != 0)
          panic("memory not on page boundary");

#ifdef M64X32     
     if ((((unsigned long) p) & ~0x7fffffff) != 0)
          panic("inaccessible memory allocated at %p", p);
#endif     

     last_addr = p + size;
     return p;
}
#endif // HAVE_MMAP

static uchar *brk;

/* get_memory -- grab one or more pages from the operating system */
void *get_memory(unsigned size, const char *reason) {
     unsigned alloc_size = round_up(size, PAGESIZE);
     void *p;

     /* This happens e.g. if custom translation makes the code size zero */
     if (alloc_size == 0) return NULL;

     DEBUG_PRINT('b', "Need %u for %s; requesting chunk of size %u\n",
                 size, reason, alloc_size);

     if (brk + alloc_size > membase + MEMSIZE)
          panic("out of memory");
     
     p = brk; brk += alloc_size;

     DEBUG_PRINT('b', "Allocated chunk at %p\n", p);

     return p;
}

void init_mem(void) {
     membase = grab_chunk(MEMSIZE);
     if (membase == NULL)
          panic("couldn't get memory");
     brk = membase;
}


/* SCRATCH ALLOCATOR */

/* Scratch storage is managed separately from the heap.  We allocate
  whole pages (e.g. for the page table) on page boundaries. Scratch
  blocks must be aligned on an 8-byte boundary for architectures that
  don't support unaligned loads and stores of uint64_t, a type that is
  used for profiling counts. */

#define SCRATCH_ALIGN 8

/* In order to manage a 4MB heap, we need about 1024 headers and 2 or
   3 page indexes, making about 8 pages of scratch storage.  We also
   need space for the program's symbol table.  Grabbing scratch space
   16 pages at a time seems a fair compromise. */

#define SCRATCH_CHUNK (16 * PAGESIZE)

/* The scratch allocator keeps hold of just one piece of free memory,
   and wastefully discards it if it is too small to satisfy the next
   memory request. */

static void *scratch_free = NULL;
static void *scratch_limit = NULL;

void *scratch_alloc(unsigned size, const char *reason) {
     unsigned alloc_size = round_up(size, SCRATCH_ALIGN);
     void *p;

     DEBUG_PRINT('b', "Scratch allocated %d bytes for %s\n", size, reason);

     if (scratch_free == NULL || alloc_size > scratch_limit - scratch_free) {
	  if (alloc_size >= SCRATCH_CHUNK/2
	      || (scratch_free != NULL
                  && scratch_limit - scratch_free >= 4*PAGESIZE))
	       /* Avoid discarding a largish piece */
	       return get_memory(alloc_size, reason);

	  scratch_free = get_memory(SCRATCH_CHUNK, "scratch");
	  scratch_limit = scratch_free + SCRATCH_CHUNK;
     }

     if (alloc_size % PAGESIZE == 0) {
	  scratch_limit -= alloc_size;
	  p = scratch_limit;
     } else {
	  p = scratch_free;
	  scratch_free += alloc_size;
     }

     ASSERT((ptrtype) p % SCRATCH_ALIGN == 0);

     return p;
}


/* BLOCK HEADERS */

/* Each heap block has a header, separate from the block itself, that
   is allocated in scratch space.  A heap block contains only one size
   of object, given by the h_objsize field; this makes it possible to
   find the start of an object given a pointer to its interior.  Also,
   heap blocks are given a timestamp that allows us to identify during
   GC which semispace they belong to. */

typedef struct _header {
     uchar *h_memory;		/* The block itself */
     unsigned h_size;		/* Size of block (bytes) */
     unsigned h_objsize;	/* Size of each object (bytes), or 0 if free */
     unsigned h_recip;          /* Reciprocal of objsize */
     unsigned h_epoch;		/* Timestamp to identify semispace */
     struct _header *h_next, *h_prev;  /* Adjacent blocks in some list */
} header;

/* Headers can become free when two blocks merge into one, so we keep
   a free list for them and allocate from it when possible */

static header *hdr_free = NULL;

/* alloc_header -- create a block header */
static header *alloc_header(void) {
     header *h;

     if (hdr_free == 0)
	  h = scratch_alloc(sizeof(header), "gc header");
     else {
	  h = hdr_free;
	  hdr_free = h->h_next;
     }

     h->h_memory = NULL;
     h->h_size = 0;
     h->h_objsize = h->h_recip = 0;
     h->h_epoch = 0;
     h->h_next = h->h_prev = 0;
     return h;
}

#define free_header(h) h->h_next = hdr_free; hdr_free = h;

/* Each block is linked into one of several doubly-linked lists: there
   are lists of free blocks of various sizes, lists of blocks that are
   in use for allocating various small sizes of object, and a list of
   blocks in use for big objects.  All these lists are given a
   dummy node to simplify pointer manipulations. */

static header *new_list(void) {
     header *h = alloc_header();
     h->h_next = h->h_prev = h;
     return h;
}

#define empty(list) (list->h_next == (list))

#define insert(h, h2)					\
     h2->h_next = h; h2->h_prev = h->h_prev;     \
     h->h_prev->h_next = h2; h->h_prev = h2;

#define unlink(h) \
     h->h_prev->h_next = h->h_next; \
     h->h_next->h_prev = h->h_prev

/* Say "for (headers(h, list))" to traverse a cyclic list of headers. */
#define headers(h, list) \
     header *h = list->h_next; h != list; h = h->h_next


/* PAGE TABLE */

/* We must deal with interior pointers, so we need to find the start
   of any object, given an address anywhere within it.  (Unlike C, we
   don't need to deal with addresses that are just off the end.)  To
   this end, we keep a kind of page table covering the whole address
   space, organising it as a two-level tree (an idea from the Boehm
   collector).  For large blocks we make several entries in the table
   point to the same block header.  All storage, both allocated and
   free, that belongs to the heap is mapped in the page table.  The
   page table also makes it easy to find the neighbours of any
   block. */

/* To use the two-level table, we need to split an address into three
   parts: the top part (10 bits for PAGESIZE = 4096), which selects
   an index; the bottom part (10 bits), which selects a page under
   that index, and the offset (12 bits) within the page.  In general,
   we arrange that a page index occupies one page itself, and
   calculate the size of the root table to cover the address space. */

#define BOT_BITS (LOG_PAGESIZE - 2)
#define BOT_SIZE (1 << BOT_BITS)
#define TOP_BITS (8*BYTES_PER_WORD - BOT_BITS - LOG_PAGESIZE)
#define TOP_SIZE (1 << TOP_BITS)

#define mask(x, n) ((x) & ((1 << (n)) - 1))

#define top_part(p)  ((p) >> (BOT_BITS + LOG_PAGESIZE))
#define bot_part(p)  mask((p) >> LOG_PAGESIZE, BOT_BITS)

/* Here's the layout of the page table; unused elements of the
   top-level table are all initialized to empty_index, a page full
   of NULLs. */

typedef header *page_index[BOT_SIZE];

static page_index *page_table[TOP_SIZE];
static page_index *empty_index;

#define get_header(p) (*page_table[top_part(p)])[bot_part(p)]

/* To assist in merging free blocks, we can find the two blocks that
   surround a given block */
#define left_neighbour(h) get_header(address(h->h_memory - 1))
#define right_neighbour(h) get_header(address(h->h_memory + h->h_size))

/* page_setup -- make page table entries point to a given header */
static void page_setup(uchar *base, unsigned size, header *h) {
     ASSERT(size % PAGESIZE == 0);
     word vbase = address(base);
     for (word p = vbase; p < vbase + size; p += PAGESIZE) {
	  /* Make sure lower index exists */
	  if (page_table[top_part(p)] == empty_index)
	       page_table[top_part(p)] =
                    scratch_alloc(sizeof(page_index), "page index");

          get_header(p) = h;
     }
}

static void init_pagetable(void) {
     empty_index = scratch_alloc(sizeof(page_index), "empty page index");
     for (int i = 0; i < TOP_SIZE; i++) page_table[i] = empty_index;
}


/* LOWER-LEVEL ALLOCATOR */

/* We maintain BIG_BLOCK free lists for free blocks of size 1, 2,
   ... BIG_BLOCK-1 pages, and a last free list for those with size >=
   BIG_BLOCK pages.  Free blocks are merged with their neighbours, and
   all storage on the free lists is zeroed.  (free_list[0] is never
   used.) 

   The purpose here is to reduce fragmentation by using small blocks
   when possible.  Since a very common case is allocating a single
   page when only a few big blocks are free, we should keep BIG_BLOCK
   fairly small, however. */

#define BIG_BLOCK 8

static header *free_list[BIG_BLOCK+1];
static unsigned gencount = 1;	    /* Timestamp */

/* make_free -- add a block to the appropriate free list */
static void make_free(header *h) {
     int index = h->h_size/PAGESIZE;

     if (index > BIG_BLOCK) index = BIG_BLOCK;

     DEBUG_PRINT('l', "Make free %p %#x (free list %d)\n", 
                 h->h_memory, h->h_size, index);

     h->h_objsize = h->h_recip = 0;
     insert(free_list[index], h);
}

/* free_block -- free a block, merging it with its neighbours */
static header *free_block(header *h, mybool mapped) {
     /* Mapped is true if this memory is being recycled: it's already
        in the page table, but we'll need to zero it. */

     header *prev = left_neighbour(h), *next = right_neighbour(h);

     /* Base and size of area where page table needs updating */
     uchar *update_mem = h->h_memory;
     unsigned update_size = (mapped ? 0 : h->h_size);

#ifdef TRACE
     if (debug['l']) {
	  printf("Freeing block at %p, size %#x\n", 
		 h->h_memory, h->h_size);

	  if (prev == NULL) 
	       printf("prev=null, "); 
	  else 
	       printf("prev=%p, ", prev->h_memory);

	  if (next == NULL) 
	       printf("next=null\n"); 
	  else 
	       printf("next=%p\n", next->h_memory);
     }
#endif

     if (mapped) memset(h->h_memory, 0, h->h_size);

     if (prev != 0 && prev->h_objsize == 0) {
	  DEBUG_PRINT('l', "Merging with prev\n");
	  unlink(prev);
	  prev->h_size += h->h_size;
	  update_mem = h->h_memory;
	  update_size = h->h_size;
	  free_header(h);
	  h = prev;
     }

     if (next != 0 && next->h_objsize == 0) {
	  DEBUG_PRINT('l', "Merging with next\n");
	  unlink(next);
	  next->h_memory = h->h_memory;
	  next->h_size += h->h_size;
	  update_mem = h->h_memory;
	  update_size = h->h_size;
	  free_header(h);
	  h = next;
     }

     if (update_size > 0)
          page_setup(update_mem, update_size, h);
     make_free(h);

     /* Return the merged block */
     return h;
}

/* find_block -- find a free block of specified size */
static header *find_block(unsigned size, unsigned objsize) {
     header *h = NULL;
     int i = min(size/PAGESIZE, BIG_BLOCK);

     ASSERT(size % PAGESIZE == 0);

     do {
	  for (headers(h2, free_list[i])) {
	       /* This always succeeds for small blocks, and gives
		  first-fit allocation for big blocks. */
	       if (size <= h2->h_size) {
		    h = h2; break;
	       }
	  }
	  i++;
     } while (h == 0 && i <= BIG_BLOCK);

     if (h == NULL) {
	  /* No suitable block was found.  Get a big chunk. */
	  unsigned chunk = max(size, HEAP_INCR);
	  GC_TRACE("[ex]");
	  ASSERT(chunk % PAGESIZE == 0);
	  h = alloc_header();
	  h->h_memory = get_memory(chunk, "heap");
	  h->h_size = chunk;
	  /* Add to the free list for merging and page table setup */
	  h = free_block(h, FALSE);
     }

     ASSERT(h->h_memory != NULL && h->h_size >= size);
     unlink(h);

     if (size < h->h_size) {
	  /* Split the block, and return the waste to the free
	     list.  It's best to use header h for the waste: that
	     way, we don't have to reset lots of page table
	     entries when we chip a small piece off a big block. */
	  header *h2 = alloc_header();
	  h2->h_memory = h->h_memory;
	  h2->h_size = size;
	  page_setup(h2->h_memory, size, h2);
		   
	  h->h_memory += size;
	  h->h_size -= size;
	  make_free(h);

	  h = h2;
     }

     h->h_objsize = objsize;
     h->h_recip = (objsize >= PAGESIZE ? 0
                   : (1<<23) - ((objsize-1)<<21)/(objsize>>2));
     h->h_epoch = gencount;
     return h;
}


/* OBJECT SIZES */

/* Requests are always rounded up to a whole number of words. Those of
   size <= MAX_SMALL_BYTES are further rounded up to one of a small
   number of sizes from the array size_bytes, and bigger requests are
   rounded up to a number of whole pages.  The size_map table gives
   the appropriate index into size_bytes for each small size in words.
   Thus size_bytes[size_map[s]-1] < 4*s <= size_bytes[size_map[s]] for
   each index s up to half the page size in words.  The sizes are
   almost all multiples of 16 bytes to help with cache alignment.
   Small objects of size size_bytes[i] are allocated by splitting up a
   block of size size_block[i]. */

#define N_SIZES (2*LOG_PAGESIZE)

#define MAX_SMALL_WORDS (PAGE_WORDS/2)
#define MAX_SMALL_BYTES (BYTES_PER_WORD * MAX_SMALL_WORDS)

static unsigned n_sizes;
static unsigned size_bytes[N_SIZES];

static unsigned char size_map[MAX_SMALL_WORDS+1];
#define pool_map(size) size_map[(size+BYTES_PER_WORD-1)/BYTES_PER_WORD]

#define GRANULE 16	/* Should be about the size of a cache line */

/* new_size -- adjust and register an object size */
static void new_size(unsigned size) {
     ASSERT(n_sizes < N_SIZES);
     size_bytes[n_sizes] = size; 
     n_sizes++;
}     

static void init_sizes(void) {
     /* Establish size_bytes and size_map.  Single-word objects
        (containing only a descriptor) are not allowed, because we
        need to assume that a pointer to the object itself, i.e. to
        the word after the descriptor, is still inside the object. The
        sequence is 4, 8, 12, 16, 24, 32 ... words. */

     unsigned k;

     n_sizes = 0; 
     new_size(16);
     k = 16;
     while (k < PAGESIZE/8) {
	  new_size(2*k);
	  new_size(3*k);
	  k *= 2;
     }
     new_size(PAGESIZE/4);
     new_size(16*(PAGESIZE/48));
     new_size(PAGESIZE/2);

     ASSERT(size_bytes[n_sizes-1] == MAX_SMALL_BYTES);

     k = 0;
     for (int i = 0; i < n_sizes; i++)
	  while (k * BYTES_PER_WORD <= size_bytes[i]) size_map[k++] = i;

     ASSERT(size_map[MAX_SMALL_WORDS] == n_sizes-1);
}


/* UPPER-LEVEL ALLOCATOR */

/* For each small size, there is a doubly-linked pool of pages
   containing objects of that size, and a separate pool for large
   objects.  A second set of pools is used during garbage collection.
   The blocks in a pools are not necessarily sorted by address. */
static header *block_pool[N_SIZES+1], *old_pool[N_SIZES+1];

/* The free storage in each pool is in the upper part of one of the
   last block of the pool. */
static uchar *free_ptr[N_SIZES+1]; /* First free object */
static int free_count[N_SIZES+1]; /* Number of free objects */

/* To allocate an object of a given size, we first round up the size,
   then look at the free storage in the pool for that size.  If there
   is none, then we try to add a free block to the pool.  But if this
   semispace is full, then we must either run the collector or expand
   the semispace (or maybe both).  We expand the semispace immediately
   if the amount of storage allocated since the last collection is
   less than THRESHOLD times the heap size.

   Running the collector may yield free space in the relevant pool,
   and may yield one or more free blocks; so afterwards we try the
   whole allocation process again. */

#define THRESHOLD 0.5

mybool gcflag = TRUE;
static unsigned alloc_since_gc = 0;
static unsigned pool_total = 0;	    /* Total size of all pools */
static unsigned heap_size = 0;	    /* Size of one semispace */

/* scavenge -- run the collector or expand the heap */
void scavenge(value *sp, unsigned size) {
     if (gcflag && heap_size > 0 
	 && alloc_since_gc > THRESHOLD * heap_size)
	  gc_collect(sp);
     else
	  heap_size += round_up(size, PAGESIZE);
}

static void add_block(int index) {
     header *h = find_block(PAGESIZE, size_bytes[index]);
     insert(block_pool[index], h);
     pool_total += PAGESIZE;
     free_ptr[index] = h->h_memory;
     free_count[index] = PAGESIZE / size_bytes[index];
}

void *gc_alloc(unsigned size, value *sp) {
     unsigned alloc_size;
     uchar *p = 0;
     header *h;

     if (debug['z']) gc_collect(sp);

     size = round_up(size, BYTES_PER_WORD);

     if (size <= MAX_SMALL_BYTES) {
	  /* Try to allocate from the appropriate pool */
	  unsigned index = pool_map(size);
	  alloc_size = size_bytes[index];
	  ASSERT(alloc_size >= size);

	  if (free_count[index] == 0) {
	       while (pool_total + PAGESIZE > heap_size
		      && free_count[index] == 0)
		    scavenge(sp, PAGESIZE);

	       if (free_count[index] == 0)
		    add_block(index);
	  }

	  p = free_ptr[index];
	  free_ptr[index] += alloc_size;
	  free_count[index]--;
     } else {
	  /* Allocate whole pages */
	  alloc_size = round_up(size, PAGESIZE);

	  while (pool_total + alloc_size > heap_size)
	       scavenge(sp, alloc_size);

	  h = find_block(alloc_size, alloc_size);
	  insert(block_pool[n_sizes], h);
	  pool_total += alloc_size;
	  p = h->h_memory;
     }

     alloc_since_gc += alloc_size;
     DEBUG_PRINT('c', "[Alloc %d %p]", size, p);
     return p;
}


/* GARBAGE COLLECTOR */

/* Now it's time to tackle the toughest part: the garbage collector
   itself.  We use a stop-and-copy method, refined to deal with the
   allocation of different sizes of objects from different blocks.
   Garbage collection works by copying needed objects out of the old
   heap space into a new space.  When an object is copied, its
   descriptor gets overwritten with the BROKEN_HEART token, and the
   second word gives the location of the copy.  Big objects that
   occupy a block to themselves are not copied but just linked into
   the new pool. */

#define BROKEN_HEART 0xbabeface

/* redirect -- translate pointer into new space */
static void redirect(word *p) {
     uchar *q, *r, *s;
     header *h;
     int index;
     unsigned objsize;

     if (*p == 0) return;
     h = get_header(*p);
     if (h == NULL) return;	/* Not in the managed heap */
     objsize = h->h_objsize;
     ASSERT(objsize > 0);

     if (objsize <= MAX_SMALL_BYTES) {
	  /* A small object */
	  index = pool_map(objsize);
	  ASSERT(size_bytes[index] == objsize);
          q  = pointer(*p); /* q is the old pointer value */
          /* Avoid a division by using the reciprocal of the objsize */
	  r = h->h_memory + objsize * (((q - h->h_memory) * h->h_recip) >> 23);
	  /* r is the start of the object containing q */

          if (((word *) r)[0] == BROKEN_HEART) 
	       s = pointer(((word *) r)[1]);
	  else {
	       /* Evacuate object at r */
	       if (free_count[index] == 0) add_block(index);
	       s = free_ptr[index];
	       memcpy(s, r, size_bytes[index]);
	       free_ptr[index] += size_bytes[index];
	       free_count[index]--;
	       ((word *) r)[0] = BROKEN_HEART;
	       ((word *) r)[1] = address(s);
	  }
	  /* s is the new location for the object r */
	  *p = address(s + (q - r));
     } else if (h->h_epoch < gencount) {
	  /* A big block, not already moved to the new semispace */
	  unlink(h);
	  insert(block_pool[n_sizes], h);
	  h->h_epoch = gencount;
     }
}

typedef int token;

/* map_next -- skip over a map item */
static token *map_next(token *p) {
     if (p[0] % 4 != 2)
	  return p+1;		/* A pointer offset or bitmap */
     
     switch (p[0] >> 2) {
     case GC_MAP >> 2:
	  return p+2;

     case GC_BASE >> 2:
          p += 2;
          while (p[0] != GC_END) p = map_next(p);
          return p+1;

     case GC_REPEAT >> 2:
     case GC_FLEX >> 2:
	  p += 4;
          while (p[0] != GC_END) p = map_next(p);
	  return p+1;

     case GC_BLOCK >> 2:
	  return p+3;
			 
     case GC_NOP >> 2:
          return p+1;
          
     default:
	  panic("*bad map code %d", p[0]);
	  return NULL;
     }
}

static void redir_bitmap(unsigned map, uchar *origin, int shift) {
     int i = -shift;
     map >>= 1;

#define mrk(j)  redirect((word *) origin + (i+j))

     while (map != 0) {
          switch (map & 15) {
          case 15: mrk(0);
          case 14: mrk(1);
          case 12: mrk(3); mrk(2); break;
          case 13: mrk(2);
          case  9: mrk(3); mrk(0); break;
          case 11: mrk(0);
          case 10: mrk(1);
          case  8: mrk(3); break;
          case  7: mrk(1);
          case  5: mrk(0);
          case  4: mrk(2); break;
          case  6: mrk(2);
          case  2: mrk(1); break;
          case  3: mrk(1);
          case  1: mrk(0);
          case  0: break;
          }

          i += 4; map >>= 4;
     }
}

static void redir_map(int *map, uchar *origin, int bmshift);

static void redir_prog(token *p, uchar *origin) {
     int count, stride, op, ndim;
     uchar *base;

     while (TRUE) {
          op = p[0];

          switch (op & 0x3) {
          case 0:
	       /* A pointer offset */
	       redirect((word *) (origin + op));
	       p++; break;

          case 1:
          case 3:
               /* A bitmap */
               redir_bitmap(op, origin, 0);
               p++; break;

          default:
               switch (op >> 2) {
               case GC_MAP >> 2:
                    redir_map(&p[1], origin, 0);
                    break;

               case GC_BASE >> 2:
                    base = origin + p[1];
                    redir_prog(p+2, base);
                    break;

               case GC_REPEAT >> 2:
                    base = origin + p[1];
                    count = p[2];
                    stride = p[3];
                    for (int i = 0; i < count; i++)
                         redir_prog(p+4, base + i*stride);
                    break;

               case GC_BLOCK >> 2:
                    base = origin + p[1];
                    count = p[2];

                    for (int i = 0; i < count; i++)
                         redirect((word *) base + i);

                    break;
			 
               case GC_FLEX >> 2:
                    /* Mark pointer in the local copy of an open array
                       parameter passed by value */

                    base = origin + p[1];
                    ndim = p[2];
                    stride = p[3];

                    /* Compute the number of elements */
                    count = 1;
                    for (int i = 0; i < ndim; i++) 
                         count *= ((word *) base)[i+1];
	       
                    /* Get address of the local copy */
                    base = pointer(((word *) base)[0]); 

                    for (int i = 0; i < count; i++)
                         redir_prog(p+4, base + i*stride);

                    break;

               case GC_END >> 2:
                    return;

               case GC_NOP >> 2:
                    break;
                    
               default:
                    panic("*bad map code %d", op);
               }

               p = map_next(p);
          }
     }
}     

/* redir_map -- interpret a pointer map, redirecting each pointer */
static void redir_map(int *map, uchar *origin, int bmshift) {
     unsigned m = *map;

     if (m == 0) return;

     DEBUG_PRINT('m', "Map %#x", m);

     if ((m & 0x1) != 0) {
	  /* A bitmap */
          DEBUG_PRINT('m', " bitmap");
          redir_bitmap(m, origin, bmshift);
     } else if ((m & 0x3) != 0) {
          /* A relative map address */
          DEBUG_PRINT('m', " relative");
          redir_prog(((token *) ((uchar *) map + (m & ~0x3))), origin);
     } else {
          /* Address of a marking program */
          DEBUG_PRINT('m', " absolute");
          redir_prog((token *) (dmem + m), origin);
     }
}

/* traverse_stack -- chain down the stack, redirecting in each frame */
static void traverse_stack(value *xsp) {
     value *f = xsp, *sp = NULL;
     unsigned pc = 0;
     word next;

     while (TRUE) {
	  subr *c = pointer(f[CP].a);
          int stkmap = 0;

	  /* Local variables and parameters */
	  DEBUG_PRINT('m', "\nFrame for %s",
                      find_proc(address(c))->p_name);
	  if (c->cp_map != 0) 
	       redir_map((int *) &c->cp_map, (uchar *) f, FRAME_SHIFT);

          /* Evaluation stack */
          if (! interpreted(c)) {
               /* Compiled primitive: f[PC].i is stack map */
               stkmap = pc;
          } else if (pc != 0 && c->cp_stkmap != 0) {
               /* Look up calling PC value in stack map table. */
               unsigned *r = (unsigned *) (dmem + c->cp_stkmap);
               DEBUG_PRINT('m', "\n<SM pc=%#x>", pc);
               while (r[0] != 0) {
                    DEBUG_PRINT('m', " %#x", r[0]);
                    if (r[0] == pc) { stkmap = r[1]; break; }
                    r += 2;
               }
          }

          if (stkmap != 0) {
               DEBUG_PRINT('m', "\nEval stack (%#x)", stkmap);
               redir_map(&stkmap, (uchar *) sp, 0);
          }

	  pc = f[PC].i; sp = f + HEAD;

          next = f[BP].a;
          if (next == 0) break;
          f = pointer(next);
     }

     DEBUG_PRINT('m', "\n");
}     
     
/* migrate -- redirect within the heap, recursively copying to new space */
static void migrate(void) {
     header *thumb[N_SIZES], *big_thumb = block_pool[n_sizes];
     uchar *finger[N_SIZES];
     mybool changed;
     int pass = 0;

     /* For each pool, we keep a 'thumb' pointing to one of the blocks
	in the pool, and a 'finger' pointing somewhere in that block.
	We're up to date with the pool when the finger coincides with
	the free pointer for the pool: that implies that the thumb is
	on the last block.  Otherwise, we must check whether the
	finger has reached the end of the block, and if so move to a
	new block.  The free pointer is never at the start of a block,
	so we can be sure there is work to do.  The migration process
	is finished when we're up to date with all the pools.

	For initialisation, we set the thumb to point to the list
	header, and also set the finger to NULL.  For an empty pool,
	free_ptr is NULL too, so that makes us up to date.  After any
	change, we must check all pools again in case more objects
	have migrated into the new space. */

     for (int i = 0; i < n_sizes; i++) {
	  thumb[i] = block_pool[i];
	  finger[i] = NULL;
     }

     do {
	  pass++; changed = FALSE;
          DEBUG_PRINT('d', "Migration pass %d\n", pass);

	  for (int i = 0; i < n_sizes; i++) {
	       while (finger[i] != free_ptr[i]) {
		    if (thumb[i] == block_pool[i] ||
                        finger[i] + size_bytes[i]
                        > thumb[i]->h_memory + PAGESIZE) {
			 thumb[i] = thumb[i]->h_next;
			 finger[i] = thumb[i]->h_memory;
		    }

		    changed = TRUE;
		    uchar *p = finger[i];
                    word d = ((word *) p)[0];
		    if (d != 0)
			 redir_map(&((int *) pointer(d))[DESC_MAP],
                                   p+BYTES_PER_WORD, 0);
		    finger[i] += size_bytes[i];
	       }
	  }

	  while (big_thumb->h_next != block_pool[n_sizes]) {
	       changed = TRUE;
	       big_thumb = big_thumb->h_next;
	       uchar *p = big_thumb->h_memory;
               word d = ((word *) p)[0];
	       if (d != 0)
		    redir_map(&((int *) pointer(d))[DESC_MAP],
                              p+BYTES_PER_WORD, 0);
	  }
     } while (changed);
}

#ifdef HAVE_SIGPROCMASK
#include <signal.h>

static sigset_t oldmask;

/* mask_signals -- block all signals */
static void mask_signals(void) {
     sigset_t mask;
     sigfillset(&mask);
     sigprocmask(SIG_SETMASK, &mask, &oldmask);
}

/* unmask_signals -- restore the old signal mask */
static void unmask_signals(void) {
     sigprocmask(SIG_SETMASK, &oldmask, NULL);
}
#else

/* On Windows and other systems, just forget it */
#define mask_signals()
#define unmask_signals()

#endif

void gc_dump(void) {
#ifdef DEBUG
     unsigned i;
     unsigned total, small_total = 0, big_total = 0, free_total = 0;

     printf("Active blocks\n");
     for (i = 0; i < n_sizes; i++) {
	  if (!empty(block_pool[i])) {
	       total = 0;
	       printf("  %4d:", size_bytes[i]);
	       for (headers(h, block_pool[i])) {
		    ASSERT(h->h_memory != NULL
                           && h->h_objsize == size_bytes[i]);
		    printf(" %p", h->h_memory);
		    total += h->h_size;
	       }
	       printf(" total %#x\n", total);
	       small_total += total;
	  }
     }
     if (!empty(block_pool[n_sizes])) {
	  printf("Big blocks:");
	  for (headers(h, block_pool[n_sizes])) {
	       ASSERT(h->h_memory != NULL
                      && h->h_objsize == h->h_size);
	       printf(" %px (%#x)", h->h_memory, h->h_size);
	       big_total += h->h_size;
	  }
     }
     printf("\n");

     printf("Free block list\n");
     for (i = 1; i <= BIG_BLOCK; i++) {
	  if (!empty(free_list[i])) {
	       if (i == BIG_BLOCK)
		    printf("  Big:");
	       else
		    printf("  %4d:", i);

	       for (headers(h, free_list[i])) {
		    ASSERT(h->h_objsize == 0);
		    printf(" %p (%#x)", h->h_memory, h->h_size);
		    free_total += h->h_size;
	       }

	       printf("\n");
	  }
     }
     printf("\n");

     printf("Small:  %10u\n", small_total);
     printf("Big:    %10u\n", big_total);
     printf("Heap:   %10u", pool_total);
     if (small_total + big_total != pool_total) printf(" (oops)");
     printf("\n");
     printf("Free:   %10u\n", free_total);
#endif
}

value *gc_collect(value *sp) {
     if (!gcflag) return sp;

     GC_TRACE("[gc");
     mask_signals();
     gencount++;
     pool_total = 0;

     /* Flip semispaces */
     for (int i = 0; i <= n_sizes; i++) {
	  header *h = block_pool[i];
          block_pool[i] = old_pool[i]; old_pool[i] = h;
	  ASSERT(empty(block_pool[i]));
	  free_ptr[i] = NULL; free_count[i] = 0;
     }

     redir_prog(gcmap, dmem);
                                /* Redirect global variables */
     traverse_stack(sp);	/* Redirect pointers in the stack */
     migrate();			/* Redirect internal pointers */

     /* Free old semispace */
     for (int i = 0; i <= n_sizes; i++) {
	  while (! empty(old_pool[i])) {
	       header *h = old_pool[i]->h_next;
	       unlink(h);
	       free_block(h, TRUE);
	  }
     }

     unmask_signals();
     alloc_since_gc = 0;
     GC_TRACE("]");
     return sp;
}

/* gc_debug -- set debugging flags */
void gc_debug(char *flags) {
     int i;

     for (i = 0; flags[i] != '\0'; i++)
	  debug[(uchar) flags[i]] = TRUE;
}

int gc_heap_size() {
     return heap_size;
}

/* gc_init -- initialise everything */
void gc_init(void) {
     unsigned i;

     init_pagetable();
     init_sizes();

     /* Set up list headers */
     for (i = 0; i <= BIG_BLOCK; i++) free_list[i] = new_list();

     for (i = 0; i <= n_sizes; i++) {
	  block_pool[i] = new_list();
	  old_pool[i] = new_list();
     }

     heap_size = INIT_HEAP;
}

/* vm_alloc -- upcall from vm to allocate code buffer */
void *vm_alloc(int size) {
     /* scratch_alloc will allocate whole pages */
     return scratch_alloc(size, "jit code");
}
