"""Metal RT comparison settings shared by the launcher and image verifier."""

from typing import NamedTuple


class ParityLane(NamedTuple):
    intersector: str
    wavefront: bool
    query_wavefront: bool

    def describe(self, query: bool = False) -> str:
        mode = "0" if query else self.intersector
        split = self.query_wavefront if query else self.wavefront
        return f"GODOT_MTL_RT_WAVEFRONT={int(split)} GODOT_MTL_RT_INTERSECTOR={mode}"


# The original wavefront test isolates scheduling. The last two isolate
# traversal while keeping the split schedule and one sample on both sides.
PARITY_LANES = {
    "full": ParityLane("1", False, False),
    "shadow": ParityLane("shadow", False, False),
    "wavefront": ParityLane("0", True, False),
    "wavefront-full": ParityLane("1", True, True),
    "wavefront-shadow": ParityLane("shadow", True, True),
}
