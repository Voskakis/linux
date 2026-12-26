K22: Programming assignment #3
Team: the exeptionals


DISCUSSION OF THE RESULTS
-------------------------

test1 prints "success" on both x86_64 and arm64. We ran it 10 times on each
architecture and it succeeded every time. The kernel must run with transparent
huge pages set to "madvise" or "never" (transparent_hugepage=madvise). With
"always", the 8 MB buffers are backed by huge pages, which have no PTE page to
expose, and test1 prints "error". The assignment lets us ignore huge pages.

test2 shows that a read of the exposed table is slow only when it causes a page
fault. All the numbers were taken inside a virtual machine without hardware
acceleration, so they should be compared with each other and not with a real
machine. test2.txt has one run for each X. The medians in Q5 come from 30 runs
for each X.


Q1: WHAT test1.c DOES
---------------------

The program sends a message through the page table instead of through memory.
It makes a random message of 256 bytes, which is 2048 bits, and uses one
virtual page for every bit. That is why each buffer is 2048 * 4 KB = 8 MB.

encode() writes to page n only if bit n of the message is 1. The write causes a
page fault and the kernel fills the PTE of that page. The pages of the 0 bits
are never touched, so their PTEs stay empty.

encode2() reaches the same result in the opposite way. It touches every page,
and then calls munmap() on the pages whose bit is 0. So this one checks that
the exposed table also follows removals, and not only new pages.

decode() never reads the buffers. It only looks in the exposed table to see
which pages are present, and rebuilds the message from that. If both decoded
messages are equal to the original, the exposed table agrees with the real one.

The two mprotect() calls at the start take away and give back the read
permission of the ept mapping, to check that it still works afterwards.


Q2: THE MISSING PARTS OF test1.c
--------------------------------

EPT_SIZE = 1ULL << 39
    A 48-bit address space has 2^(48-12) = 2^36 pages, and each PTE is 8 = 2^3
    bytes, so the flat table needs 2^39 bytes (512 GB of virtual space).

MEM_SIZE = STR_SIZE << 15
    Each character has 8 = 2^3 bits, and each bit needs a page of 2^12 bytes.
    So we need 2^15 bytes for each character.

mmap() of ptr1 and ptr2
    PROT_READ | PROT_WRITE, because encode() writes to the pages, and
    MAP_PRIVATE | MAP_ANONYMOUS, because we want plain memory without a file
    that is allocated only when we touch it.

decode()

    void decode(char *msg, char *ptr, unsigned long *ept) {
        for (size_t i = 0; i < STR_SIZE; i++) {
            unsigned char decoded = 0;

            for (int bit = 0; bit < 8; bit++) {
                size_t page_index = ((unsigned long)ptr >> 12) + 8 * i + bit;
                if (ept[page_index] & 1UL)
                    decoded |= 1U << bit;
            }
            msg[i] = (char)decoded;
        }
    }

    The table is flat, so the PTE of an address is at index address >> 12. Bit j
    of character i was stored in page 8 * i + j of the buffer, so we add that to
    the index of the first page. Then we check bit 0 of the PTE. It is the
    present bit on x86_64 and the valid bit on arm64, so the same code works on
    both.


Q3: DOES test1 PRINT "success"?
-------------------------------

Yes, on both architectures.

The exposed table is not a copy. ept_fault() finds the physical page that holds
the real PTEs and maps that same page in user space. When the kernel fills or
clears a PTE inside it, we see the change immediately. This is why the pages
removed by munmap() in encode2() show up as 0.

The only thing that can become old is which PTE page a slot points to. For this
reason the slot is cleared, in memory and in the TLB, every time a PTE page is
added (pmd_install), removed (free_pte_range, zap_pte_range) or moved (mremap).
The next read then faults and finds the correct page.


Q4: WHAT HAPPENS IN test2.c
---------------------------

Start: mmap() of p only creates a VMA. No page is allocated and the PTE of p is
empty. The slot of the exposed table that covers p is also not mapped yet.

Before printf 1: reading ept[p >> 12] causes a page fault in the ept mapping and
ept_fault() walks the page table of the process for p.
  - If there is no PTE page for the 2 MB area of p, it maps the zero page.
  - If there is already one, because of a neighbouring mapping, it maps that
    page, and the entry of p in it is empty.
Both cases print 0. The default page table has not changed for p. Only the
entries of the ept mapping itself were added.

Before printf 2: the slot is already mapped, so there is no fault. It prints 0
again and nothing changes in either table.

p[0] = 'C': this is a normal page fault on p. If there was no PTE page, the
kernel allocates one with __pte_alloc(), and pmd_install() connects it and
clears the exposed slot that was showing the zero page. Then a physical page is
allocated for p and its PTE is filled.

Before printf 3: if the slot was cleared, the read faults again and ept_fault()
now maps the real PTE page. If the real PTE page was mapped from the beginning,
there is no fault. In both cases we see the new PTE. For example, on x86_64:
    0x8000000001c30067 -> PFN 0x1c30, and the flags present, writable, user,
                          accessed, dirty and no-execute

Before printf 4: no fault, and the same value is printed.

End: munmap() of p clears its PTE. If the PTE page is not needed any more, the
exposed slot is cleared first and then the page is freed. The last munmap()
removes the exposed table.


Q5: TIMES FOR DIFFERENT VALUES OF X
-----------------------------------

Median of 30 runs, in ns:

    x86_64     read 1    read 2    read 3    read 4
    X = 5       61215       660     26167       342
    X = 10      64890       465     28177       434
    X = 15      63385       491     25006       328
    X = 20      64458       627     26771       419

    arm64      read 1    read 2    read 3    read 4
    X = 5       54047       810       349       435
    X = 10      53402       868       586       426
    X = 15      55781       724       431       514
    X = 20      53212       820     30244       624

Read 1 is always slow because it always faults. Reads 2 and 4 are always fast
because the slot is already mapped.

The interesting one is read 3. On x86_64 it is slow for every X. On arm64 it is
fast for X = 5, 10 and 15, and slow only for X = 20. In other words it is about
50 to 90 times slower when X = 20.

The reason is not the size itself but where mmap() puts p. We printed the
addresses with a modified copy of test2 to check this. On arm64 the small
mappings (1 page for X = 5 and 10, 8 pages for X = 15) fit in a gap next to the
shared libraries. That 2 MB area already has a PTE page, so read 1 maps the real
PTE page and writing to p does not add a new one. The slot stays valid and read
3 does not fault. For X = 20 we need 256 pages, which do not fit in the gap, so
p goes below the ept mapping, where there is no PTE page yet. Read 1 maps the
zero page, the write to p allocates a PTE page and clears the slot, and read 3
has to fault again.

On x86_64 p was placed right below the ept mapping for every X, so there was
never a PTE page and read 3 always faults. With a different libc or a different
address layout the small values of X could behave like arm64.


BONUS: A SERVER THAT NEVER WAITS FOR THE DISK
---------------------------------------------

The code is in bonus/flash.c and the results in bonus/results.txt.

Idea. The Flash web server has one event loop that serves all the requests from
memory-mapped files. If it touches a page that is not in memory, the page fault
stops the whole server until the disk answers. So before each access Flash asks
the kernel with mincore() if the page is there, and if not, it gives the request
to a helper thread. This works, but it costs one system call for every request,
even when the page is in memory, which is the usual case.

With the exposed page table the server does not need to ask. It reads bit 0 of
ept[address >> 12], which is one memory read.

Program. flash.c is a minimal version of this design. It has 128 MB of content,
of which 32 MB are always in memory. The disk is simulated with userfaultfd: a
missing page arrives 2 ms after the first access. The same server runs in three
ways: without any check, with mincore() and with ept. Every page that is sent is
also checked, so a wrong answer from the exposed table that led to wrong content
would stop the program.

Results (median of 5 rounds).

                                            none    mincore        ept
    x86_64  cost of one check (ns)             -       2987          2
            requests/s, all in memory    1065796     236670    1076357
            latency p50 (us)                 1.5        5.9        1.5
            latency p99 (us)              2236.9       84.0       74.6

    arm64   cost of one check (ns)             -       5654          1
            requests/s, all in memory    1762616     152783    1784977
            latency p50 (us)                 1.6        9.3        1.7
            latency p99 (us)              2347.4      332.4      231.6

1% of the requests need the disk. The latencies are only for the other requests,
whose page is in memory.

  - Without a check the server is fast, but its p99 is more than 2 ms, because
    requests wait behind the ones that need the disk.
  - With mincore() this problem is solved, but the server handles 4.5 times
    fewer requests on x86_64 and 11.5 times fewer on arm64.
  - With ept we get both: the throughput of the server without a check, and a
    low p99 like the one with mincore().

Limits. System calls are slower than normal in our virtual machine, so these
ratios are bigger than on a real machine. Natively on our computer mincore()
takes about 0.5 us and copying a 4 KB page about 0.4 us, so there we would
expect a gain of about 2 times, and not 4.5 or 11.5. We could not measure ept
natively. The difference in p99 between mincore and ept is small, and we do not
consider it a result. Also, a page can be removed between the check and the
access. Then the server waits for the disk once, but it still sends the correct
content. The same is true for mincore().


GRADING OF THE SUBMISSION
-------------------------

Grade: 80/100

/dev/ept works on x86_64 and arm64, test1 and test2 give the expected results,
and the bonus shows a clear benefit. We did not give a higher grade because
test1 depends on the huge page setting, and the bonus is a small simulation and
not a real web server.
