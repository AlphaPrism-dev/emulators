# SPDX-License-Identifier: GPL-2.0-or-later
import ctypes as ct


class SiteFilter(ct.Structure):
    """Keep the native lookup table and Python callback alive with the CPU."""

    callback = ct.CFUNCTYPE(None, ct.c_uint64)
    _fields_ = [('first', ct.c_uint64), ('words', ct.c_size_t), ('sites', ct.c_char_p),
                ('dispatch', callback), ('hook', ct.c_size_t)]

    def __init__(self, core, library, sites, handler):
        super().__init__()
        self.first = min(sites)
        self.words = (max(sites) - self.first) // 4 + 1
        flags = bytearray(self.words)
        for pc in sites:
            flags[(pc - self.first) // 4] = 1
        self.sites = bytes(flags)

        def invoke(pc):
            try:
                handler(core.cpu, pc, 4, None)
            except BaseException as exc:
                # ctypes would otherwise print and suppress this exception.
                core.filter_error = exc
                core.cpu.emu_stop()

        self.dispatch = self.callback(invoke)
        self.library = ct.CDLL(library)
        install = self.library.install_filter
        install.argtypes = [ct.c_void_p, ct.POINTER(SiteFilter), ct.c_size_t]
        install.restype = ct.c_int
        if install(core.cpu._uch, ct.byref(self), ct.sizeof(self)):
            raise ValueError("Cannot install MIPS extension callback filter")

    def remove(self, core):
        # Registered directly with the C library, outside Uc.hook_add.
        remove = self.library.uc_hook_del
        remove.argtypes = [ct.c_void_p, ct.c_size_t]
        remove.restype = ct.c_int
        if remove(core.cpu._uch, self.hook):
            raise ValueError("Cannot remove MIPS extension callback filter")
        core.filters.remove(self)


class NativeLoop(ct.Structure):
    """Keep the callback library and the shared state alive with the MBP core."""

    start, end = 0x80018F8C, 0x8001941C
    _fields_ = [('y', ct.c_void_p), ('analyzed', ct.c_uint32), ('consumed', ct.c_uint32),
                ('status', ct.c_uint32), ('cost', ct.c_uint32), ('seen', ct.c_uint32),
                ('local', ct.c_uint32 * 4096), ('bits', ct.c_uint32 * 32400),
                ('ram', ct.c_void_p), ('hook', ct.c_size_t), ('row_costs', ct.c_uint32 * 135),
                ('motion', ct.c_void_p)]

    def __init__(self, core, path):
        super().__init__()
        self.library = ct.CDLL(str(path))
        self.library.install_loop.argtypes = [ct.c_void_p, ct.POINTER(NativeLoop), ct.c_size_t]
        self.library.install_loop.restype = ct.c_int
        offset = 0x2BB000
        ram = core.cpu.beaune_ram
        if (len(ram) < offset + 0x400000 or
                core.cpu.mem_read(0x18F8C, 0xD7C) != ram[offset + 0x18F8C:offset + 0x19D08]):
            raise ValueError("Unexpected MBP0 RAM mapping")
        self.ram = ct.addressof(ct.c_char.from_buffer(ram, offset))
        if self.library.install_loop(core.cpu._uch, ct.byref(self), ct.sizeof(self)):
            raise ValueError("Cannot install MBP loop callbacks. Rebuild A7R2_MBP_LOOP with this checkout.")
        core.hook(self.end, self.leave)

    def prepare(self, core, probe, y):
        if not 0 <= y <= len(core.cpu.beaune_ram) - 3840 * 2160:
            raise ValueError("UHD luma plane exceeds Beaune RAM")
        self.y = ct.addressof(ct.c_char.from_buffer(core.cpu.beaune_ram, y))
        self.probe, self.core = probe, core
        self.motion = None
        if probe.motion is not None:
            if (probe.motion.typecode, probe.motion.itemsize, len(probe.motion)) != ('H', 2, 32400):
                raise ValueError("Expected one native uint16 MES cost per macroblock")
            self.motion = probe.motion.buffer_info()[0]
        self.analyzed, self.consumed, self.seen = 4, 0, 0
        self.row_costs[:] = [0] * 135
        self.bits[:] = [probe.picture.bits(i) for i in range(32400)]

    def leave(self, m, pc, size, user):
        if (self.status or self.seen or self.analyzed != 32400 or self.consumed != 32396
                or self.probe.analyzed != 4 or self.probe.results or self.probe.cost is not None):
            raise ValueError("Incomplete native MBP loop")
        self.motion = None
        self.probe.analyzed, self.probe.consumed = self.analyzed, self.consumed
        # The first four blocks were consumed by Python after prepare().
        for row, cost in enumerate(self.row_costs):
            self.probe.row_costs[row] += cost
        for k in (0x3D0, 0x93E, 0x42E, 0x42F, 0x430, 0x433, 0x464, 0x465, 0x466,
                  0x467, 0x46E, 0x46F, 0x470, 0x471, 0x472, 0x473, 0x476, 0x48E):
            self.core.local[k] = self.local[k]
