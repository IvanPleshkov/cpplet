// The heap of the compiler itself: `operator new` / `operator delete` for blocks of at most 1024 bytes.
//
// A compilation makes and drops millions of small blocks (nodes, their child lists, names, candidate lists); with
// the C library's allocator a pair costs about 220 instructions, a sixth of all that cpplet does. Here a block comes
// from the free list of its size and goes back to it, about 20 instructions. Larger blocks are the C library's.
//
// One range of addresses is reserved at the first allocation and handed out in pages of 64 KiB, each for one size,
// so that the address alone says whose a block is and how large. A page is never given back. If the range cannot be
// reserved, or is used up, every further block is the C library's.
//
// Whoever looks for memory errors has the C library's heap: a build with -fsanitize=address, hwaddress, thread or memory
// does not contain this one, so a use-after-free is seen as before, and valgrind's memcheck puts its own operators in
// place of these. In every other build CPPLET_SYSTEM_HEAP=1 leaves all blocks to the C library: for -fsanitize=leak,
// which no macro announces, or to see whether a fault depends on which addresses are used again. cpplet compiled by
// itself does not have this heap.
//
// The compiler starts no thread (cpplet-test and the runner of generated programs start processes), and generated
// programs are linked with src/rt/ alone, which does not have this heap either. The lists belong to a thread all the
// same, so a thread that is started one day needs no lock here.
#if defined(__linux__) && defined(__LP64__) && !defined(__cpplet__) && !defined(__SANITIZE_ADDRESS__) \
    && !defined(__SANITIZE_HWADDRESS__) && !defined(__SANITIZE_THREAD__)
#define CPPLET_HOST_HEAP 1
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(hwaddress_sanitizer) || __has_feature(thread_sanitizer) \
    || __has_feature(memory_sanitizer)
#undef CPPLET_HOST_HEAP
#endif
#endif
#endif

#ifdef CPPLET_HOST_HEAP

#include <sys/mman.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

namespace {

constexpr std::size_t kGrain = 16;
constexpr std::size_t kLargestSmall = 1024;
constexpr std::size_t kSizes = kLargestSmall / kGrain + 1;
constexpr unsigned kPageShift = 16;
constexpr std::size_t kPages = std::size_t(1) << 20;   // 64 GiB of addresses

struct FreeBlock {
    FreeBlock* next;
};
struct SizeList {
    FreeBlock* free;
    char* fresh;        // the rest of the newest page, never used yet
    char* fresh_end;
};
// Trivial, so that a block can be freed by the last destructor of a thread. A block freed by another thread than the
// one that made it stays with the thread that freed it.
thread_local SizeList lists[kSizes];

std::uintptr_t region = 0;
std::size_t region_bytes = 0;   // zero: nothing is reserved, no block is ours
std::atomic<std::size_t> pages_used{0};
std::uint8_t page_size_class[kPages];
static_assert(kSizes <= 256, "a size class fits a byte");

// The first allocation is made before `main`, by one thread.
bool reserve_region() {
    static const bool reserved = [] {
        const char* off = std::getenv("CPPLET_SYSTEM_HEAP");
        if (off && *off == '1') return false;
        // Valgrind has no 64 GiB to give.
        for (std::size_t bytes = kPages << kPageShift; bytes >= std::size_t(1) << 32; bytes /= 2) {
            void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            if (p == MAP_FAILED) continue;
            // The trees fill hundreds of megabytes and are walked again and again.
            madvise(p, bytes, MADV_HUGEPAGE);
            region = reinterpret_cast<std::uintptr_t>(p);
            region_bytes = bytes;
            break;
        }
        return region_bytes != 0;
    }();
    return reserved;
}

void* from_system(std::size_t n) {
    for (;;) {
        if (void* p = std::malloc(n ? n : 1)) return p;
        std::new_handler h = std::get_new_handler();
        if (!h) throw std::bad_alloc();
        h();
    }
}

__attribute__((noinline)) void* from_fresh(std::size_t size_class) {
    if (size_class == 0) size_class = 1;
    const std::size_t bytes = size_class * kGrain;
    SizeList& l = lists[size_class];
    if (static_cast<std::size_t>(l.fresh_end - l.fresh) < bytes) {
        if (!reserve_region()) return from_system(bytes);
        const std::size_t pages = region_bytes >> kPageShift;
        if (pages_used.load(std::memory_order_relaxed) >= pages) return from_system(bytes);
        const std::size_t page = pages_used.fetch_add(1, std::memory_order_relaxed);
        if (page >= pages) return from_system(bytes);
        page_size_class[page] = static_cast<std::uint8_t>(size_class);
        l.fresh = reinterpret_cast<char*>(region + (page << kPageShift));
        l.fresh_end = l.fresh + (std::size_t(1) << kPageShift);
    }
    void* p = l.fresh;
    l.fresh += bytes;
    return p;
}

inline void give_back(void* p) noexcept {
    const std::uintptr_t offset = reinterpret_cast<std::uintptr_t>(p) - region;
    if (offset >= region_bytes) {
        std::free(p);   // also a null pointer: `region` is no small number
        return;
    }
    SizeList& l = lists[page_size_class[offset >> kPageShift]];
    FreeBlock* b = static_cast<FreeBlock*>(p);
    b->next = l.free;
    l.free = b;
}

}  // namespace

// The array and the non-throwing forms of the library call these.
void* operator new(std::size_t n) {
    if (n > kLargestSmall) return from_system(n);
    const std::size_t size_class = (n + kGrain - 1) / kGrain;
    SizeList& l = lists[size_class];
    if (FreeBlock* b = l.free) {
        l.free = b->next;
        return b;
    }
    return from_fresh(size_class);
}
void operator delete(void* p) noexcept { give_back(p); }
void operator delete(void* p, std::size_t) noexcept { give_back(p); }

#endif
