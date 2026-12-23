/*
 * RgfxRegisterMailbox: BAR 0 where it is RAM rather than the device's registers, as on VMware,
 * whose hypervisor maps no device of a host process's into the guest but whose host shares the
 * guest's RAM. The IOPCIDevice that stands for the device there says so with the property
 * kRgfxMailboxProperty; its BAR 0 is a page of RAM the guest and the host both reach, and each
 * register access is a request in one of the page's slots, which the host carries out on the
 * device (rvg_graphics_device_mmio_read and _write_taking) and answers. A thread's accesses keep
 * their order, each waiting for its answer, as a read or a non-posted write of MMIO does; the
 * host takes the slots of several threads as it finds them.
 *
 * The page (all little-endian u32):
 *   0     magic, RGFX_MAILBOX_MAGIC once the host serves the page, else anything
 *   4     version, RGFX_MAILBOX_VERSION
 *   8     the host's epoch: a new value at each host start
 *   12    pending interrupt vectors, bit v for vector v: the host sets bits, the guest takes them
 *   16    RGFX_MAILBOX_GUEST_MAGIC while the guest waits for the host, else anything
 *   20    the guest's heartbeat: a count the guest steps while it waits for the host
 *   24    the epoch the guest's device was published for, 0 while it has none yet,
 *         RGFX_MAILBOX_SERVED_SPENT once it was taken away, and RGFX_MAILBOX_SERVED_LATE where
 *         the guest found no host before its WindowServer started (the guest's)
 *   28    the host's heartbeat: a count the host steps while it serves the page
 *   32    how long, in microseconds, the guest's thread that takes the pending vectors spins on
 *         them after it took some, before it sleeps (0: it sleeps at once): the host's, which it
 *         may change while it serves. A guest's sleep ends on its timer, whose tick may be far
 *         longer than the host's answer (about 0.5 ms on VMware on Windows)
 *   64    RGFX_MAILBOX_SLOTS slots of RGFX_MAILBOX_SLOT_SIZE bytes: state, op, offset, value
 *
 * The page and the region behind it are RAM the guest's firmware set aside: until then they are
 * the guest's own memory. So the host writes nothing there, and makes no region there, before
 * it has seen the guest's heartbeat step under the guest's magic, which only a guest that set
 * them aside writes; bytes an earlier boot left behind do not step. The guest clears the magic
 * at its start, so a magic another boot's host left is never taken for a host serving this one,
 * and steps the heartbeat for as long as it runs, so a host started later finds it. A host that
 * finds its magic gone takes it as the guest's restart: it lets the device go, and makes a new
 * one once the heartbeat steps again.
 *
 * The device a guest publishes lives as long as the host's epoch it was published for. The guest
 * takes it away, as a device pulled out, when the host's magic goes (the host stopped), when the
 * epoch changes, or when the host's heartbeat stands still for RGFX_MAILBOX_HOST_GONE_NS (the
 * host died); once its drivers have stopped it writes RGFX_MAILBOX_SERVED_SPENT at offset 24.
 * It publishes no other device until it restarts: the kext drives one device a boot, its state
 * kept for the kernel's life (RgfxAcceleratorContexts.cpp). A host that starts over a page whose
 * magic is still there (its predecessor died) clears the magic, waits for offset 24 to leave
 * the epoch it read there, and serves only while it reads 0; a host whose guest took the device
 * away lets its device go and waits for the guest's restart, which writes 0.
 *
 * A guest publishes the device only for a host it found before its WindowServer started: one
 * whose WindowServer runs writes RGFX_MAILBOX_SERVED_LATE at offset 24 instead, and publishes
 * none until it restarts, as for a device taken away. macOS's WindowServer takes a GPU that
 * arrives while it runs, at the login window as on the desktop, as a fatal error (macOS 26.7.3:
 * an assertion on its display presents), which a QEMU guest, whose device is there from its
 * first instruction, never meets. A host that reads it lets any device it made go and waits for
 * the guest's restart.
 *
 * A slot's state moves FREE -> CLAIMED (the guest, which then writes op, offset and value) ->
 * POSTED (the guest) -> BUSY (the host, as it takes it) -> DONE (the host, with a read's answer
 * in value) -> FREE (the guest, once it read the value). A guest that has waited past
 * RGFX_MAILBOX_TIMEOUT_NS for a POSTED slot, or sees the host's magic go, takes it back
 * (POSTED -> FREE): a read then answers all ones, as a read nothing answers does on PCI, and a
 * write is dropped. A BUSY slot is waited
 * for however long the host takes: a STATUS write of 0 waits for the GPU's work. A slot the guest
 * finds FREE or CLAIMED while it waits was cleared by a host that started over the page: the
 * access answers all ones at once.
 */

#ifndef RGFX_REGISTER_MAILBOX_HPP
#define RGFX_REGISTER_MAILBOX_HPP

#include <stdint.h>

#define RGFX_MAILBOX_MAGIC 0x574D5652u /* "RVMW" */
#define RGFX_MAILBOX_VERSION 1u
#define RGFX_MAILBOX_MAGIC_OFFSET 0u
#define RGFX_MAILBOX_VERSION_OFFSET 4u
#define RGFX_MAILBOX_EPOCH_OFFSET 8u
#define RGFX_MAILBOX_PENDING_OFFSET 12u
#define RGFX_MAILBOX_GUEST_MAGIC 0x474D5652u /* "RVMG" */
#define RGFX_MAILBOX_GUEST_OFFSET 16u
#define RGFX_MAILBOX_HEARTBEAT_OFFSET 20u
#define RGFX_MAILBOX_SERVED_OFFSET 24u
#define RGFX_MAILBOX_SERVED_SPENT 0xffffffffu
#define RGFX_MAILBOX_SERVED_LATE 0xfffffffeu
#define RGFX_MAILBOX_HOST_BEAT_OFFSET 28u
#define RGFX_MAILBOX_SPIN_OFFSET 32u
#define RGFX_MAILBOX_SLOTS_OFFSET 64u
#define RGFX_MAILBOX_SLOT_SIZE 16u
#define RGFX_MAILBOX_SLOTS 32u
#define RGFX_MAILBOX_TIMEOUT_NS 2000000000ull
#define RGFX_MAILBOX_HOST_GONE_NS 5000000000ull

/* The host advertises the VMware-backdoor fast path at this offset: when the field's high 16 bits are
 * RGFX_MAILBOX_BACKDOOR_READY, its low 16 bits are the backdoor command number, and a register access
 * is a synchronous port I/O carried out in the host's handler on this vCPU thread, with no slot and no
 * host poll (the in-process backend, host/reims-vmware-host/src/{mailbox,vmx}.rs). The field is 0 while
 * the host offers no backdoor (a remote host, or one whose vmx it could not verify) and on a host that
 * does not know this field: the guest then uses the slot protocol below, which every host serves. */
#define RGFX_MAILBOX_BACKDOOR_OFFSET 40u
#define RGFX_MAILBOX_BACKDOOR_READY 0x4244u /* "BD" in the field's high 16 bits */

/* The backdoor's own protocol, mirrored from host/reims-vmware-host/src/vmx.rs (keep the two in step).
 * In: eax = magic, ecx low 16 = command, ecx high 16 = op, ebx = register offset, esi = a write's
 * value; `in eax, dx` with dx = port. Out: eax = a read's value (or HELLO's reply), ebx =
 * RGFX_BDOOR_STATUS_PREFIX | a status code. An unregistered command leaves ebx unchanged and answers
 * eax all ones, so the prefix tells our handler's answer from a command that is not ours. */
#define RGFX_BDOOR_MAGIC 0x564D5868u
#define RGFX_BDOOR_PORT 0x5658u
#define RGFX_BDOOR_OP_READ 0u
#define RGFX_BDOOR_OP_WRITE 1u
#define RGFX_BDOOR_OP_POLL 2u
#define RGFX_BDOOR_OP_HELLO 3u
#define RGFX_BDOOR_STATUS_PREFIX 0x52564D00u
#define RGFX_BDOOR_STATUS_MASK 0xFFFFFF00u
#define RGFX_BDOOR_ST_OK 0u
#define RGFX_BDOOR_ST_DEFERRED 1u

enum : uint32_t {
	kRgfxSlotFree = 0,
	kRgfxSlotClaimed = 1,
	kRgfxSlotPosted = 2,
	kRgfxSlotBusy = 3,
	kRgfxSlotDone = 4,
};

enum : uint32_t {
	kRgfxMailboxRead = 0,
	kRgfxMailboxWrite = 1,
};

/* The IOPCIDevice property that says BAR 0 is the mailbox page. */
#define kRgfxMailboxProperty "RgfxRegisterMailbox"

#if defined(KERNEL)
#include <kern/clock.h>

static inline void rgfxMailboxPause()
{
#if defined(__x86_64__)
	__builtin_ia32_pause();
#else
	__asm__ volatile("yield");
#endif
}

#if defined(__x86_64__)
/* The VMware backdoor, carried out in the host's handler on this vCPU thread. On macOS the compiler
 * keeps %rbx for itself (it mistakes it for the PIC register, Radar 7304232), so %rbx is saved on the
 * stack and passed through this struct rather than a "b" constraint, as open-vm-tools' Backdoor_InOut
 * does (open-vm-tools/lib/backdoor/backdoorGcc64.c). Fields are 64-bit so the moves are movq; only the
 * low 32 bits carry the protocol. */
typedef struct {
	uint64_t rax, rbx, rcx, rdx, rsi;
} RgfxBackdoorRegs;

static inline void rgfxBackdoorInOut(RgfxBackdoorRegs *r)
{
	uint64_t dummy;
	__asm__ __volatile__("pushq %%rbx"           "\n\t"
	                     "pushq %%rax"           "\n\t"
	                     "movq 32(%%rax), %%rsi" "\n\t"
	                     "movq 24(%%rax), %%rdx" "\n\t"
	                     "movq 16(%%rax), %%rcx" "\n\t"
	                     "movq  8(%%rax), %%rbx" "\n\t"
	                     "movq   (%%rax), %%rax" "\n\t"
	                     "inl %%dx, %%eax"       "\n\t" /* NB: there is no inq */
	                     "xchgq %%rax, (%%rsp)"  "\n\t"
	                     "movq %%rsi, 32(%%rax)" "\n\t"
	                     "movq %%rdx, 24(%%rax)" "\n\t"
	                     "movq %%rcx, 16(%%rax)" "\n\t"
	                     "movq %%rbx,  8(%%rax)" "\n\t"
	                     "popq          (%%rax)" "\n\t"
	                     "popq %%rbx"            "\n\t"
	                     : "=a"(dummy)
	                     : "0"(r)
	                     : "rcx", "rdx", "rsi", "memory");
}

/* One backdoor register command. Returns the host handler's eax; *status gets ebx (the prefix and a
 * status code where our handler ran, or the unchanged offset where the command is not ours). */
static inline uint32_t rgfxBackdoorCall(uint32_t cmd, uint32_t op, uint32_t offset, uint32_t value,
                                        uint32_t *status)
{
	RgfxBackdoorRegs r;
	r.rax = RGFX_BDOOR_MAGIC;
	r.rbx = offset;
	r.rcx = (op << 16) | (cmd & 0xFFFFu);
	r.rdx = RGFX_BDOOR_PORT;
	r.rsi = value;
	rgfxBackdoorInOut(&r);
	*status = static_cast<uint32_t>(r.rbx);
	return static_cast<uint32_t>(r.rax);
}

/* A register access over the backdoor. On success it writes a read's value (0 for a write) to *out and
 * returns true; where the command did not answer ours (a teardown race) it returns false and the
 * caller falls back to the slot protocol. A STATUS write of 0 the host defers to a thread of its own
 * and answers DEFERRED; the guest polls until it is done, as the slot path waits on a BUSY slot. */
static inline bool rgfxBackdoorAccess(uint32_t cmd, uint32_t op, uint32_t offset, uint32_t value,
                                      uint32_t *out)
{
	uint32_t status = 0;
	uint32_t answer = rgfxBackdoorCall(cmd, op, offset, value, &status);
	if ((status & RGFX_BDOOR_STATUS_MASK) != RGFX_BDOOR_STATUS_PREFIX)
		return false;
	while ((status & 0xFFu) == RGFX_BDOOR_ST_DEFERRED) {
		rgfxMailboxPause();
		answer = rgfxBackdoorCall(cmd, RGFX_BDOOR_OP_POLL, 0, 0, &status);
		if ((status & RGFX_BDOOR_STATUS_MASK) != RGFX_BDOOR_STATUS_PREFIX)
			return false;
	}
	*out = op == RGFX_BDOOR_OP_WRITE ? 0u : answer;
	return true;
}
#endif /* __x86_64__ */

/* One register access through the mailbox page `page` (rgfxMailboxRead/Write below). */
static inline uint32_t rgfxMailboxAccess(volatile uint8_t *page, uint32_t op, uint32_t offset,
                                         uint32_t value)
{
	volatile uint32_t *magic = reinterpret_cast<volatile uint32_t *>(page + RGFX_MAILBOX_MAGIC_OFFSET);
	if (__atomic_load_n(magic, __ATOMIC_ACQUIRE) != RGFX_MAILBOX_MAGIC)
		return 0xffffffffu;
#if defined(__x86_64__)
	/* Fast path: where the host offers its backdoor, a register access is one synchronous port I/O into
	 * its handler on this vCPU thread, with no slot and no host poll. The offer (and so the command) is
	 * per host epoch: a new host clears it, and advertises again once it serves. */
	volatile uint32_t *advert = reinterpret_cast<volatile uint32_t *>(page + RGFX_MAILBOX_BACKDOOR_OFFSET);
	uint32_t offer = __atomic_load_n(advert, __ATOMIC_ACQUIRE);
	if ((offer >> 16) == RGFX_MAILBOX_BACKDOOR_READY) {
		uint32_t bop = op == kRgfxMailboxWrite ? RGFX_BDOOR_OP_WRITE : RGFX_BDOOR_OP_READ;
		uint32_t out = 0xffffffffu;
		if (rgfxBackdoorAccess(offer & 0xFFFFu, bop, offset, value, &out))
			return out;
		/* The command did not answer ours (a host tearing down): fall through to the slot protocol. */
	}
#endif
	uint64_t timeout = 0;
	nanoseconds_to_absolutetime(RGFX_MAILBOX_TIMEOUT_NS, &timeout);
	const uint64_t deadline = mach_absolute_time() + timeout;
	for (;;) {
		for (uint32_t i = 0; i < RGFX_MAILBOX_SLOTS; i++) {
			volatile uint32_t *slot = reinterpret_cast<volatile uint32_t *>(
			    page + RGFX_MAILBOX_SLOTS_OFFSET + i * RGFX_MAILBOX_SLOT_SIZE);
			uint32_t expected = kRgfxSlotFree;
			if (!__atomic_compare_exchange_n(slot, &expected, kRgfxSlotClaimed, false,
			                                 __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
				continue;
			slot[1] = op;
			slot[2] = offset;
			slot[3] = value;
			__atomic_store_n(slot, kRgfxSlotPosted, __ATOMIC_RELEASE);
			for (;;) {
				const uint32_t state = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
				if (state == kRgfxSlotDone) {
					const uint32_t answer = slot[3];
					__atomic_store_n(slot, kRgfxSlotFree, __ATOMIC_RELEASE);
					return answer;
				}
				if (state == kRgfxSlotPosted &&
				    (mach_absolute_time() > deadline ||
				     __atomic_load_n(magic, __ATOMIC_ACQUIRE) != RGFX_MAILBOX_MAGIC)) {
					expected = kRgfxSlotPosted;
					if (__atomic_compare_exchange_n(slot, &expected, kRgfxSlotFree, false,
					                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
						return 0xffffffffu;
				}
				if (state != kRgfxSlotPosted && state != kRgfxSlotBusy)
					return 0xffffffffu;
				rgfxMailboxPause();
			}
		}
		if (mach_absolute_time() > deadline)
			return 0xffffffffu;
		rgfxMailboxPause();
	}
}

static inline uint32_t rgfxMailboxRead(volatile uint8_t *page, uint32_t offset)
{
	return rgfxMailboxAccess(page, kRgfxMailboxRead, offset, 0);
}

static inline void rgfxMailboxWrite(volatile uint8_t *page, uint32_t offset, uint32_t value)
{
	rgfxMailboxAccess(page, kRgfxMailboxWrite, offset, value);
}
#endif /* KERNEL */

#endif /* RGFX_REGISTER_MAILBOX_HPP */
