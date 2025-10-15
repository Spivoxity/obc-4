/*
 * loader.c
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
#include "keiko.h"
#include "exec.h"
#include <string.h>
#include <assert.h>

/* get_int -- get a 4-byte value in portable byte order */
static int get_int(uchar *p) {
     return (p[3]<<24) + (p[2]<<16) + (p[1]<<8) + p[0];
}

/* Here is the still centre of the whirling vortex that is byte-order
   independence.  The compiler output, Kieko assembly language, is
   plain text.  The assembler/linker translates this into a byte-order
   independent file of object code.  

   The bytecode in this file contains one and two byte embedded
   constants that are in little-endian order, and the bytecode
   interpreter puts the bytes together where necessary, respecting the
   little-endian order in the code even on a big-endian machine.  (It
   has to address bytecode one byte a time anyway, because of
   alignment restrictions.)

   The data segment in the object code consists of 4-byte words, and
   these are relocated when the program is loaded.  Some of these
   words contain character data for string constants, and they require
   no relocation.  Some words contain integer or floating-point
   constants, and they are relocated by swapping the byte order if
   necessary.  Finally, some words contain addresses in the data or
   code segment, and they are relocated by swapping the byte order as
   needed, and adding the base address of the segment in question.
   Thus in the running program, both the memory and the evaluation
   stack contain only values in native byte order -- and all pointers
   are represented as absolute addresses, enabling the program to live
   in harmony with a conservative garbage collector.

   One final twist: double-precision values are always stored as two
   words, with each word in native byte order, but with the less
   significant word first, even on a big-endian machine.  This is ok,
   because these values are always loaded and stored one word at a
   time, and assembled into native order immediately before doing
   arithmetic. */

static FILE *binfp;

static int binread(void *buf, int size) {
     return fread(buf, 1, size, binfp);
}

#define REL_BLOCK 1024

static void reloc(const unsigned rbuf[], int size) {
     for (int i = 0; i < size; i++) {
          value *p = (value *) (dmem + rbuf[i]);
          switch ((*p).a) {
          case INTERP: * (primitive **) p = interpreter; break;
          case DLTRAP: * (primitive **) p = dltrap; break;
          default:
               panic("bad subr code %x\n", (*p).a);
          }
     }
}

static void relocate(int size) {
     unsigned rbuf[REL_BLOCK];
     int nbytes;

     for (int base = 0; base < size; base += nbytes) {
          nbytes = min(size-base, 4*REL_BLOCK);
          binread(rbuf, nbytes);
          reloc(rbuf, nbytes/4);
     }
}

static int bingetc(void) {
     char buf[1];
     if (binread(buf, 1) == 0) return EOF;
     return buf[0];
}

/* read_int -- input a 4-byte value in portable byte order */
static int read_int() {
     uchar buf[4];
     binread(buf, 4);
     return get_int(buf);
}

/* read_string -- input a null-terminated string, allocate space dynamically */
static char *read_string() {
     int n = 0;
     int c;
     char *p;
     char buf[256];
     
     do {
	  c = bingetc();
	  if (c == EOF) panic("*unexpected EOF");
          if (n >= 256) panic("symbol too long");
	  buf[n++] = c;
     } while (c != '\0');

     p = scratch_alloc(n, "string");
     strcpy(p, buf);
     return p;
}

/* read_symbols -- read symbol table */
static void read_symbols(int dseg) {
     word addr;
     int chksum, nlines;
#ifdef DEBUG
     const char *kname;
#define debug_kind(n) kname = n
#else
#define debug_kind(n)
#endif
	  
     for (int i = 0; i < nsyms; i++) {
	  int kind = read_int();
	  char *name = read_string(); 

	  switch (kind) {
	  case X_MODULE:
	       debug_kind("Module");
	       addr = address(dmem + read_int()); 
	       chksum = read_int();
	       nlines = read_int();
	       make_module(name, addr, chksum, nlines);
	       break;

	  case X_PROC:
	       debug_kind("Proc");
	       addr = address(dmem + read_int()); 
	       make_proc(name, addr);
	       break;
		    
	  case X_DATA:
	       debug_kind("Data");
	       addr = address(dmem + read_int()); 
	       make_symbol("data", name, addr);
	       break;

	  case X_LINE:
	       debug_kind("Line");
	       addr = read_int();
	       make_symbol("line", name, addr);
	       break;

	  default:
	       debug_kind("Unknown"); 
	       addr = 0;
	       panic("*bad symbol %s", name);
	  }

#ifdef DEBUG
	  if (dflag >= 1) printf("%s %s = %#x\n", kname, name, addr);
#endif
     }

     fix_sizes(dseg);
}

/* load_file -- load a file of object code */
void load_file(FILE *bfp) {
     trailer t;

     binfp = bfp;

     /* Get trailer */
     fseek(binfp, - (long) sizeof(trailer), SEEK_END);
     int nread = fread(&t, 1, sizeof(trailer), binfp);
     if (nread != sizeof(trailer)) panic("couldn't read trailer");

     /* Check magic numbers */
     if (nread < sizeof(trailer))
	  panic("couldn't read trailer");
     if (strncmp((char *) t.magic, MAGIC, 4) != 0)
	  panic("bad magic number\n%s",
		"[The program you are running is not a valid"
		" Oberon bytecode file]");
     if (t.sig != SIG)
	  panic("bad signature %#0.8x\n%s\n%s", t.sig,
		"[Although this appears to be an Oberon bytecode file,",
		"  it needs a different version of the runtime system]");

     /* Decode the other data */
     code_size = t.segment[S_CODE];
     stack_size = t.segment[S_STACK];
     nmods = t.nmods; nprocs = t.nprocs; 
     nsyms = t.nsyms;
     int start = t.start;

#ifdef DEBUG
     if (dflag >= 1) {
	  printf("csize = %u, dsize = %u, bss = %u, stk = %u\n", 
		 t.segment[S_CODE], t.segment[S_DATA], 
		 t.segment[S_BSS], t.segment[S_STACK]);
	  printf("nmods = %d, nprocs = %d, nsyms = %d\n",
		 nmods, nprocs, nsyms);
     }
#endif

     /* Allocate data segment first */
     dmem = get_memory(t.segment[S_DATA]+t.segment[S_BSS], "data segment");
     imem = get_memory(t.segment[S_CODE], "code segment");
     stack = get_memory(stack_size, "stack");     

     assert(dmem == membase);

     fseek(binfp, start, SEEK_END);
     binread(imem, t.segment[S_CODE]);
     binread(dmem, t.segment[S_DATA]);
     memset(dmem+t.segment[S_DATA], 0, t.segment[S_BSS]);
     relocate(t.segment[S_RELOC]);
     if (nsyms > 0) read_symbols(t.segment[S_DATA]);
     
     entry = (subr *) &dmem[t.entry];
     gcmap = (int *) &dmem[t.gcmap];
     if (t.libdir != 0)
	  libpath = (char *) &dmem[t.libdir];
}
