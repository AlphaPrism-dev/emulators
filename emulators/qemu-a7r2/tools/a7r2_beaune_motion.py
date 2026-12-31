# SPDX-License-Identifier: GPL-2.0-or-later
"""Optional motion measurements on the two VDI previews selected by MES."""

from array import array
import struct

from a7r2_beaune_video import WIDTH as FULL_WIDTH, HEIGHT as FULL_HEIGHT, PITCH_HEIGHT, UHD_GRID

WIDTH, HEIGHT, STRIDE_HEIGHT = FULL_WIDTH // 4, FULL_HEIGHT // 4, PITCH_HEIGHT // 4
ROWS, COLS = UHD_GRID.rows, UHD_GRID.columns


class MotionSearch:
    """DIS seeds one translation per UHD macroblock. Refine by luma SAD."""

    def __init__(self):
        import cv2
        import numpy as np
        self.flow = cv2.DISOpticalFlow_create(cv2.DISOPTICAL_FLOW_PRESET_ULTRAFAST)
        self.y, self.x = np.indices((HEIGHT, WIDTH), dtype=np.float32)

    def measure(self, first, second):
        """Return dx, dy in preview pixels and SAD from first to second."""
        import cv2
        import numpy as np

        def plane(data):
            if len(data) != WIDTH * STRIDE_HEIGHT:
                raise ValueError("Expected a 960 x 544 VDI plane")
            return np.frombuffer(data, dtype=np.uint8, count=WIDTH * HEIGHT).reshape(HEIGHT, WIDTH)

        def sad(a, b):
            diff = cv2.absdiff(a, b).reshape(ROWS, 4, COLS, 4)
            return diff.sum(axis=(1, 3), dtype=np.int16)

        a, b = plane(first), plane(second)
        best = np.zeros((ROWS, COLS, 3), dtype="<i2")
        best[:, :, 2] = sad(a, b)
        if not best[:, :, 2].any():
            return best
        field = self.flow.calc(a, b, None)
        seeds = np.rint(cv2.resize(field, (COLS, ROWS), interpolation=cv2.INTER_AREA))
        # Evaluate one vector over each 4 x 4 patch. Reject partial blocks
        # at the borders. Ties retain zero motion in flat or repeated areas.
        for dx, dy in ((0, 0), (1, 0), (-1, 0), (0, 1), (0, -1)):
            vx, vy = seeds[:, :, 0] + dx, seeds[:, :, 1] + dy
            mx = self.x + cv2.resize(vx, (WIDTH, HEIGHT), interpolation=cv2.INTER_NEAREST)
            my = self.y + cv2.resize(vy, (WIDTH, HEIGHT), interpolation=cv2.INTER_NEAREST)
            ref = cv2.remap(b, mx, my, cv2.INTER_NEAREST)
            cost = sad(a, ref)
            better = ((cost < best[:, :, 2]) & (mx[::4, ::4] >= 0) & (my[::4, ::4] >= 0)
                      & (mx[3::4, 3::4] < WIDTH) & (my[3::4, 3::4] < HEIGHT))
            for i, values in enumerate((vx, vy, cost)):
                best[:, :, i][better] = values[better]
        return best

    def costs(self, reference, current):
        # Anchor the field to the picture being coded. The MES1 trace
        # uses the opposite direction, so it cannot supply this array.
        field = self.measure(current, reference)
        costs = array("H")
        # Scale 4x4 preview SAD to the area of a 16x16 block (max 65280).
        costs.frombytes((field[:, :, 2].astype("=u2") * 16).tobytes())
        return costs


class MotionTrace:
    """Stream records to a new private file, without modifying the guest ABI."""

    def __init__(self, path):
        self.search = MotionSearch()
        self.stream = path.open("xb")
        self.stream.write(struct.pack("<4sIII", b"MES1", COLS, ROWS, 4))

    def __call__(self, words, first, second):
        field = self.search.measure(first, second)
        self.stream.write(struct.pack("<3I", words[0], words[4], words[6]))
        self.stream.write(field.tobytes())

    def close(self):
        self.stream.close()
