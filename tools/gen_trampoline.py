#!/usr/bin/env python3
"""Assemble the code-redirect trampolines, verify every displacement, emit the C++ arrays.

Guards #3 and #4 are code redirects, not SEH hooks: the engine jumps *through* a
hand-assembled block that adds the missing null check and lands on one of three
addresses inside the hooked function. A wrong rip-relative displacement or rel8
assembles perfectly happily and silently corrupts the pathfinder, and the
`static_assert(sizeof(code) == ...)` in NavmeshGuard.cpp catches a size change
but NOT a wrong displacement. So nothing here is typed by hand -- the labels and
slot names are the source of truth and every offset is computed.

Run after ANY edit to the trampoline, and paste both the layout comment and the
byte array back into BuildBuildThreadTrampoline():

    python3 tools/gen_trampoline.py
"""
import struct
import subprocess
import sys
import tempfile
import os

G3_SLOTS = dict(continuePtr=0x40, skipPtr=0x48, nullPtr=0x50,
                counter=0x58, lastIndex=0x60, lastCount=0x64)
G4_SLOTS = dict(continuePtr=0x40, skipPtr=0x48, counter=0x50,
                lastNode=0x58, lastSlot=0x60)
LIST_SLOTS = dict(resume1Ptr=0x50, resume2Ptr=0x58, counter=0x60)
PAGE_SLOTS = dict(resumePtr=0x40, donePtr=0x48, counter=0x50)
BLOCK_SIZE = 0x68


class Asm:
    def __init__(self, slots):
        self.slots = slots
        self.b = bytearray()
        self.fix = []
        self.lbl = {}

    @property
    def pc(self):
        return len(self.b)

    def label(self, n):
        self.lbl[n] = self.pc

    def raw(self, *bs):
        self.b += bytes(bs)

    def rel8(self, op, tgt):
        self.raw(op, 0)
        self.fix.append(('r8', self.pc - 1, self.pc, tgt))

    def ripd(self, prefix, slot):
        self.raw(*prefix)
        at = self.pc
        self.raw(0, 0, 0, 0)
        self.fix.append(('r32', at, self.pc, slot))

    def resolve(self):
        for kind, at, nxt, tgt in self.fix:
            d = (self.lbl[tgt] if kind == 'r8' else self.slots[tgt]) - nxt
            if kind == 'r8':
                assert -128 <= d <= 127, f"rel8 to {tgt} out of range: {d}"
                self.b[at] = d & 0xFF
            else:
                struct.pack_into('<i', self.b, at, d)
        return bytes(self.b)


def emit(name, slots, build, note):
    a = Asm(slots)
    build(a)
    code = a.resolve()
    assert len(code) <= min(slots.values()), f"{name}: code overruns the data slots"

    with tempfile.TemporaryDirectory() as d:
        binpath = os.path.join(d, "tramp.bin")
        with open(binpath, "wb") as f:
            f.write(code)
        out = subprocess.run(["objdump", "-D", "-b", "binary", "-m", "i386:x86-64",
                              "-M", "intel", binpath],
                             capture_output=True, text=True).stdout

    inv = {v: k for k, v in slots.items()}
    bad = 0
    print(f"\n{'=' * 74}\n{name} -- code {len(code):#x} bytes, block {BLOCK_SIZE:#x}\n{note}\n{'=' * 74}")
    riprefs = []
    for line in out.split("\n"):
        if ":\t" not in line:
            continue
        ann = ""
        if "rip+" in line:
            addr = int(line.split(":")[0].strip(), 16)
            disp = int(line.split("rip+")[1].split("]")[0], 16)
            slot = int(line.split("# ")[1].split()[0], 16)     # objdump puts an instruction of 8 bytes on two lines: take its own sum, not the bytes of this line
            nbytes = slot - disp - addr
            nm = inv.get(slot)
            if nm is None:
                bad += 1
                ann = f"   ==> !!! UNKNOWN SLOT {slot:#x} !!!"
            else:
                ann = f"   ==> {nm} @ {slot:#x}"
                riprefs.append((addr + nbytes - 4, addr + nbytes, slot, nm))
        print(line + ann)

    print(f"\ncode ends {len(code):#x}, first data slot {min(slots.values()):#x}")
    print("\nC++ literal:")
    rows = [", ".join(f"0x{x:02X}" for x in code[i:i + 8]) for i in range(0, len(code), 8)]
    print("  " + ",\n  ".join(rows) + ",")
    print(f"\nstatic_assert(sizeof(...) == {len(code):#x});")
    print("\nRipRef table for the install-time self-check "
          "{dispAt, nextInsn, slot}:")
    for da, ni, slot, nm in riprefs:
        print(f"  {{{da:#04x}, {ni:#04x}, k...{nm[0].upper() + nm[1:]}Off}},   // {nm}")
    return bad


def guard3(a):
    a.raw(0x48, 0x85, 0xDB)                             # test rbx,rbx
    a.rel8(0x74, 'NULLPATH')                            # je   NULLPATH   (the missing check)
    a.raw(0xF7, 0x43, 0x10, 0x20, 0x08, 0x00, 0x00)     # test [rbx+0x10],0x820   (original)
    a.rel8(0x75, 'SKIPJMP')                             # jne  SKIPJMP            (original)
    a.ripd((0xFF, 0x25), 'continuePtr')                 # jmp  [rip+continuePtr]
    a.label('NULLPATH')
    a.ripd((0x48, 0xFF, 0x05), 'counter')               # inc  qword [rip+counter]
    a.ripd((0x89, 0x3D), 'lastIndex')                   # mov  [rip+lastIndex],edi
    a.raw(0x8B, 0x46, 0x10)                             # mov  eax,[rsi+0x10]   (entry count)
    a.ripd((0x89, 0x05), 'lastCount')                   # mov  [rip+lastCount],eax
    a.ripd((0xFF, 0x25), 'nullPtr')                     # jmp  [rip+nullPtr]    -> loop tail
    a.label('SKIPJMP')
    a.ripd((0xFF, 0x25), 'skipPtr')                     # jmp  [rip+skipPtr]


def guard4(a):
    a.raw(0x48, 0x85, 0xFF)                             # test rdi,rdi            (original)
    a.rel8(0x74, 'SKIPJMP')                             # je   SKIPJMP            (original)
    a.raw(0x48, 0x8B, 0xC7)                             # mov  rax,rdi
    a.raw(0x48, 0xC1, 0xE8, 0x2F)                       # shr  rax,47   -- user-space canonical?
    a.rel8(0x75, 'BAD')                                 # jne  BAD
    a.raw(0x40, 0xF6, 0xC7, 0x07)                       # test dil,7    -- 8-byte aligned?
    a.rel8(0x75, 'BAD')                                 # jne  BAD
    a.raw(0x48, 0x81, 0xFF, 0x00, 0x00, 0x01, 0x00)     # cmp  rdi,0x10000
    a.rel8(0x72, 'BAD')                                 # jb   BAD      -- null page / tiny
    a.ripd((0xFF, 0x25), 'continuePtr')                 # jmp  [rip+continuePtr]
    a.label('BAD')
    a.ripd((0x48, 0x89, 0x3D), 'lastNode')              # mov  [rip+lastNode],rdi
    a.ripd((0x48, 0x89, 0x15), 'lastSlot')              # mov  [rip+lastSlot],rdx
    a.ripd((0x48, 0xFF, 0x05), 'counter')               # inc  qword [rip+counter]
    a.label('SKIPJMP')
    a.ripd((0xFF, 0x25), 'skipPtr')                     # jmp  [rip+skipPtr]



def moved_list(a):
    # Two entries in one block. The disp8 of both `mov r,[rbx+disp]` (where the list keeps its buffer) is 8 in the first copy and 0 in the second: the installer writes it.
    a.raw(0x48, 0x89, 0x5D, 0x08)                       # mov  [rbp+8],rbx         (original)
    a.raw(0x49, 0x8B, 0xCF)                             # mov  rcx,r15             (original)
    a.raw(0x48, 0x8B, 0x7B, 0x08)                       # mov  rdi,[rbx+disp]      the buffer before the add
    a.ripd((0xFF, 0x25), 'resume1Ptr')                  # jmp  [rip+resume1Ptr]
    a.label('AFTER')
    a.raw(0x48, 0x8B, 0x4B, 0x08)                       # mov  rcx,[rbx+disp]      (original) the buffer after it
    a.raw(0x48, 0x8B, 0xD1)                             # mov  rdx,rcx
    a.raw(0x48, 0x2B, 0xD7)                             # sub  rdx,rdi
    a.rel8(0x74, 'SAME')                                # je   SAME                the list did not move
    a.raw(0x48, 0x01, 0x95, 0xA0, 0x00, 0x00, 0x00)     # add  [rbp+0xA0],rdx      the loop's place
    a.raw(0x48, 0x01, 0x54, 0x24, 0x68)                 # add  [rsp+0x68],rdx      the loop's end
    a.ripd((0xF0, 0x48, 0xFF, 0x05), 'counter')         # lock inc qword [rip+counter]
    a.label('SAME')
    a.raw(0x8B, 0xD0)                                   # mov  edx,eax             (original)
    a.ripd((0xFF, 0x25), 'resume2Ptr')                  # jmp  [rip+resume2Ptr]


def page_end(a):
    a.raw(0x49, 0x83, 0xC6, 0x08)                       # add  r14,8               (original)
    a.raw(0x49, 0x8D, 0x8C, 0x24, 0x00, 0x01, 0x00, 0x00)  # lea rcx,[r12+0x100]   (original) the page's end
    a.raw(0x4C, 0x3B, 0xF3)                             # cmp  r14,rbx             the list's end?
    a.rel8(0x75, 'GO')                                  # jne  GO
    a.raw(0x4C, 0x3B, 0xF1)                             # cmp  r14,rcx             the page's end too?
    a.rel8(0x75, 'DONE')                                # jne  DONE
    a.raw(0x48, 0x83, 0x39, 0x00)                       # cmp  qword [rcx],0       and is there a next page?
    a.rel8(0x74, 'DONE')                                # je   DONE
    a.ripd((0xF0, 0x48, 0xFF, 0x05), 'counter')         # lock inc qword [rip+counter]: the game would have gone on
    a.label('DONE')
    a.ripd((0xFF, 0x25), 'donePtr')                     # jmp  [rip+donePtr]
    a.label('GO')
    a.ripd((0xFF, 0x25), 'resumePtr')                   # jmp  [rip+resumePtr]


bad = 0
bad += emit("the moved list -- navmesh radius query, copies one and two", LIST_SLOTS, moved_list,
            "the list grew while the loop reads it -> the loop's two saved addresses move with it")
bad += emit("the page's end -- navmesh radius query, copy three", PAGE_SLOTS, page_end,
            "the list's end is checked before the jump to the next page")
bad += emit("guard #3 -- dynamic-navmesh build thread entry walk", G3_SLOTS, guard3,
            "rbx == 0 -> the loop tail (no ref was taken, so nothing to release)")
bad += emit("guard #4 -- navmesh obstacle tree walk", G4_SLOTS, guard4,
            "a node pointer that cannot be a heap object -> the engine's own\n"
            "'empty subtree' path, which nulls the slot and returns")
sys.exit(1 if bad else 0)
