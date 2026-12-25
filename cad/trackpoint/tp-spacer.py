"""Trackpoint spacer: plain M2 washer between a metal ear of the trackpoint sensor and
the underside of the main PCB. Two per half, one per screw (H6, H7). Keeps the four
screw heads on the sensor PCB off the main PCB.

    python tp-spacer.py      writes tp-spacer-1.0mm.step and .stl next to this file
"""
import pathlib
import cadquery as cq

OUTER, HOLE, THICKNESS = 5.0, 2.2, 1.0   # mm

spacer = cq.Workplane("XY").circle(OUTER / 2).circle(HOLE / 2).extrude(THICKNESS)
out = pathlib.Path(__file__).parent
for ext in ("step", "stl"):
    cq.exporters.export(spacer, str(out / f"tp-spacer-{THICKNESS}mm.{ext}"), tolerance=0.01, angularTolerance=0.1)
