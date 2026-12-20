"""A recording stand-in for the NXOpen Python API, for testing Chudware's NX journals without NX.

It models only the classes, members and enums the journal library uses, with the signatures
the NXOpen reference gives them (builders from ``workPart.Features``, ``RightHandSide``
expressions, ``ScCollector`` rules, ``Section.AddToSection``...). A member the model does not
know, an argument of the wrong type or count, or a builder committed without the inputs NX
needs raises, so a typo or a misuse in the journal fails the test. Every call is appended to
``world.log`` as ``(name, args)`` for order checks.

This checks the journal against this model of the API, not against NX: the journals are still
unrun in real NX until someone runs one there.
"""

from __future__ import annotations

import sys
import types
from typing import Any, Callable, Optional


class World:
    """What the fake NX session sees: edges and planar faces to pick from, the mass properties
    to report, and builder kinds NX should refuse."""

    def __init__(self):
        self.log: list[tuple] = []
        self.edges: list[list[float]] = []    # each edge is reduced to its closest point
        self.faces: list[tuple] = []           # (point, outward normal, box6)
        self.mass: Callable[[list], tuple] = lambda bodies: (0.0, (0.0, 0.0, 0.0))
        self.refuse: set[str] = set()          # builder kinds whose CommitFeature raises
        self.parts: list["Part"] = []


world = World()


def _log(name: str, *args) -> None:
    world.log.append((name,) + args)


def _need(cond: bool, what: str) -> None:
    if not cond:
        raise TypeError(what)


# -- values --------------------------------------------------------------------------------
class Point3d:
    def __init__(self, x: float, y: float, z: float):
        for v in (x, y, z):
            _need(isinstance(v, float), "Point3d takes three floats")
        self.X, self.Y, self.Z = x, y, z

    def xyz(self):
        return [self.X, self.Y, self.Z]


class Vector3d(Point3d):
    pass


class Matrix3x3:
    __slots__ = ("Xx", "Xy", "Xz", "Yx", "Yy", "Yz", "Zx", "Zy", "Zz")

    def __init__(self):
        for k in self.__slots__:
            setattr(self, k, 0.0)


class _Enum:
    def __init__(self, owner: str, name: str):
        self.owner, self.name = owner, name

    def __repr__(self):
        return f"{self.owner}.{self.name}"


def _enum(owner: str, *names: str):
    cls = type(owner.rsplit(".", 1)[-1], (), {})
    for n in names:
        setattr(cls, n, _Enum(owner, n))
    cls._owner = owner
    return cls


def _is(value, enum_cls) -> bool:
    return isinstance(value, _Enum) and value.owner == enum_cls._owner


class Expression:
    def __init__(self):
        self._rhs: Optional[str] = None

    @property
    def RightHandSide(self):
        return self._rhs

    @RightHandSide.setter
    def RightHandSide(self, v):
        _need(isinstance(v, str), "Expression.RightHandSide takes a string")
        float(v)   # the journal only writes plain numbers
        self._rhs = v


class _Strict:
    """An object whose settable members are declared: ``_members = {name: check}``."""
    _members: dict = {}

    def __setattr__(self, k, v):
        if k.startswith("_"):
            return object.__setattr__(self, k, v)
        check = type(self)._members.get(k)
        if check is None:
            raise AttributeError(f"{type(self).__name__} has no settable member {k!r}")
        _need(check(v), f"{type(self).__name__}.{k} = {v!r}: wrong type")
        _log(f"{type(self).__name__}.{k}", v)
        object.__setattr__(self, k, v)


# -- tagged objects ------------------------------------------------------------------------
_tags = iter(range(1000, 10 ** 9))


class NXObject:
    Null = None

    def __init__(self):
        self.Tag = next(_tags)
        self.name = ""

    def SetName(self, name):
        _need(isinstance(name, str), "SetName takes a string")
        _log("SetName", type(self).__name__, name)
        self.name = name


class SmartObject(NXObject):
    UpdateOption = _enum("NXOpen.SmartObject.UpdateOption", "WithinModeling", "AfterModeling")


class Point(SmartObject):
    def __init__(self, p):
        super().__init__()
        self.p = p


class Direction(SmartObject):
    def __init__(self, o, v):
        super().__init__()
        self.o, self.v = o, v


class Axis(SmartObject):
    pass


class Plane(SmartObject):
    pass


class NXMatrix(NXObject):
    pass


class Curve(NXObject):
    pass


class Edge(NXObject):
    def __init__(self, point):
        super().__init__()
        self.point = point


class Face(NXObject):
    def __init__(self, point, normal, box):
        super().__init__()
        self.point, self.normal, self.box = point, normal, box


class Body(NXObject):
    IsSolidBody = True

    def GetEdges(self):
        return [Edge(list(p)) for p in world.edges]

    def GetFaces(self):
        return [Face(*f) for f in world.faces]


def _all(items, cls) -> bool:
    return isinstance(items, list) and len(items) > 0 and all(isinstance(x, cls) for x in items)


def _p3(v):
    return isinstance(v, Point3d) and not isinstance(v, Vector3d)


def _v3(v):
    return isinstance(v, Vector3d)


# -- sketches ------------------------------------------------------------------------------
class Sketch(NXObject):
    Null = None
    ViewReorient = _enum("NXOpen.Sketch.ViewReorient", "FalseValue", "TrueValue")
    InferConstraintsOption = _enum("NXOpen.Sketch.InferConstraintsOption",
                                   "InferNoConstraints", "InferCoincidentConstraints")
    UpdateLevel = _enum("NXOpen.Sketch.UpdateLevel", "SketchOnly", "Model")

    def __init__(self):
        super().__init__()
        self.Feature = Feature("SketchFeature")
        self.active = False
        self.curves: list = []

    def Activate(self, reorient):
        _need(_is(reorient, Sketch.ViewReorient), "Sketch.Activate(ViewReorient)")
        _need(not self.active, "sketch already active")
        _log("Sketch.Activate")
        self.active = True

    def AddGeometry(self, curve, infer):
        _need(self.active, "Sketch.AddGeometry on an inactive sketch")
        _need(isinstance(curve, Curve), "Sketch.AddGeometry(Curve, ...)")
        _need(_is(infer, Sketch.InferConstraintsOption), "Sketch.AddGeometry(.., Infer...)")
        _log("Sketch.AddGeometry", curve.kind)
        self.curves.append(curve)

    def Deactivate(self, reorient, level):
        _need(self.active, "Sketch.Deactivate on an inactive sketch")
        _need(_is(reorient, Sketch.ViewReorient) and _is(level, Sketch.UpdateLevel),
              "Sketch.Deactivate(ViewReorient, UpdateLevel)")
        _log("Sketch.Deactivate", len(self.curves))
        self.active = False


class SketchInPlaceBuilder(_Strict):
    _members = {"PlaneReference": lambda v: isinstance(v, Plane)}

    def Commit(self):
        _need("PlaneReference" in self.__dict__, "SketchInPlaceBuilder needs PlaneReference")
        _log("SketchInPlaceBuilder.Commit")
        return Sketch()

    def Destroy(self):
        _log("SketchInPlaceBuilder.Destroy")


# -- sections and collectors ---------------------------------------------------------------
class SelectionRule:
    def __init__(self, kind, items):
        self.kind, self.items = kind, items


class Section(NXObject):
    Mode = _enum("NXOpen.Section.Mode", "Create", "Edit", "Remove")

    def __init__(self):
        super().__init__()
        self.rules: list = []

    def AllowSelfIntersection(self, flag):
        _need(isinstance(flag, bool), "Section.AllowSelfIntersection(bool)")

    def AddToSection(self, rules, seed, start, end, help_point, mode, chain_within_feature):
        _need(_all(rules, SelectionRule), "AddToSection(rules[], ...)")
        _need(seed is None and start is None and end is None, "AddToSection seed/connectors")
        _need(_p3(help_point), "AddToSection help point is a Point3d")
        _need(_is(mode, Section.Mode) and isinstance(chain_within_feature, bool),
              "AddToSection(..., Section.Mode, bool)")
        _log("Section.AddToSection", [r.kind for r in rules])
        self.rules += rules


class ScCollector(NXObject):
    def __init__(self):
        super().__init__()
        self.rules: list = []

    def ReplaceRules(self, rules, create_rule_descriptors):
        _need(_all(rules, SelectionRule) and isinstance(create_rule_descriptors, bool),
              "ScCollector.ReplaceRules(rules[], bool)")
        _log("ScCollector.ReplaceRules", [r.kind for r in rules])
        self.rules = rules


class ScRuleFactory:
    def CreateRuleCurveFeature(self, features):
        _need(_all(features, Feature), "CreateRuleCurveFeature(Feature[])")
        return SelectionRule("CurveFeature", features)

    def CreateRuleEdgeDumb(self, edges):
        _need(_all(edges, Edge), "CreateRuleEdgeDumb(Edge[])")
        return SelectionRule("EdgeDumb", edges)

    def CreateRuleFaceDumb(self, faces):
        _need(_all(faces, Face), "CreateRuleFaceDumb(Face[])")
        return SelectionRule("FaceDumb", faces)


# -- features and builders -----------------------------------------------------------------
class Feature(NXObject):
    Null = None

    def __init__(self, kind, bodies=()):
        super().__init__()
        self.kind, self._bodies = kind, list(bodies)

    def GetBodies(self):
        return list(self._bodies)


class HolePackage(Feature):
    Null = None


BooleanType = _enum("NXOpen.GeometricUtilities.BooleanOperation.BooleanType",
                    "Create", "Unite", "Subtract", "Intersect")


class BooleanOperation(_Strict):
    BooleanType = BooleanType
    _members = {"Type": lambda v: _is(v, BooleanType)}

    def __init__(self):
        object.__setattr__(self, "targets", [])

    def SetTargetBodies(self, bodies):
        _need(_all(bodies, Body), "SetTargetBodies(Body[])")
        _log("BooleanOperation.SetTargetBodies", len(bodies))
        object.__setattr__(self, "targets", list(bodies))


ExtendType = _enum("NXOpen.GeometricUtilities.Extend.ExtendType", "Value", "UntilNext",
                   "UntilSelected", "UntilExtended", "ThroughAll", "Symmetric")


class Extend(_Strict):
    ExtendType = ExtendType
    _members = {"TrimType": lambda v: _is(v, ExtendType)}

    def __init__(self):
        object.__setattr__(self, "Value", Expression())


class Limits:
    def __init__(self):
        self.StartExtend, self.EndExtend = Extend(), Extend()


class _FeatureBuilder(_Strict):
    kind = "Feature"
    boolean = False

    def __init__(self, part):
        object.__setattr__(self, "_part", part)
        object.__setattr__(self, "_done", False)
        if self.boolean:
            object.__setattr__(self, "BooleanOperation", BooleanOperation())

    def validate(self):
        pass

    def CommitFeature(self):
        _need(not self._done, f"{self.kind}: CommitFeature after Destroy")
        self.validate()
        if self.kind in world.refuse:
            _log(f"{self.kind}.CommitFeature", "refused")
            raise RuntimeError(f"NX refused the {self.kind}")
        bodies = []
        if self.boolean:
            op = self.BooleanOperation
            _need("Type" in op.__dict__, f"{self.kind}: BooleanOperation.Type not set")
            if op.Type.name == "Create":
                body = Body()
                self._part.Bodies.append(body)
                bodies = [body]
            else:
                _need(op.targets, f"{self.kind}: {op.Type.name} without target bodies")
                _need(all(any(t is b for b in self._part.Bodies) for t in op.targets),
                      f"{self.kind}: a target body is not in the part")
                if op.Type.name == "Unite" and len(op.targets) > 1:
                    for extra in op.targets[1:]:
                        self._part.Bodies.remove(extra)
                bodies = [op.targets[0]]
        _log(f"{self.kind}.CommitFeature")
        f = Feature(self.kind, bodies)
        self._part.Features.made.append(f)
        return f

    def Destroy(self):
        _log(f"{self.kind}.Destroy")
        object.__setattr__(self, "_done", True)


class ExtrudeBuilder(_FeatureBuilder):
    kind, boolean = "ExtrudeBuilder", True
    _members = {"Section": lambda v: isinstance(v, Section),
                "Direction": lambda v: isinstance(v, Direction),
                "DistanceTolerance": lambda v: isinstance(v, float)}

    def __init__(self, part):
        super().__init__(part)
        object.__setattr__(self, "Limits", Limits())

    def validate(self):
        _need("Section" in self.__dict__ and self.Section.rules, "extrude needs a section")
        _need("Direction" in self.__dict__, "extrude needs a direction")
        for lim in (self.Limits.StartExtend, self.Limits.EndExtend):
            _need("TrimType" in lim.__dict__, "extrude limit TrimType not set")
            if lim.TrimType.name == "Value":
                _need(lim.Value.RightHandSide is not None, "extrude limit value not set")


class RevolveBuilder(_FeatureBuilder):
    kind, boolean = "RevolveBuilder", True
    _members = {"Section": lambda v: isinstance(v, Section),
                "Axis": lambda v: isinstance(v, Axis)}

    def __init__(self, part):
        super().__init__(part)
        object.__setattr__(self, "Limits", Limits())

    def validate(self):
        _need("Section" in self.__dict__ and "Axis" in self.__dict__,
              "revolve needs a section and an axis")
        _need(self.Limits.EndExtend.Value.RightHandSide is not None, "revolve end angle")


class EdgeBlendBuilder(_FeatureBuilder):
    kind = "EdgeBlendBuilder"
    _members = {"Tolerance": lambda v: isinstance(v, float)}

    def __init__(self, part):
        super().__init__(part)
        object.__setattr__(self, "chainsets", [])

    def AddChainset(self, collector, radius):
        _need(isinstance(collector, ScCollector) and isinstance(radius, str),
              "AddChainset(ScCollector, str)")
        float(radius)
        _log("EdgeBlendBuilder.AddChainset", radius)
        self.chainsets.append(collector)
        return len(self.chainsets) - 1

    def validate(self):
        _need(self.chainsets, "edge blend needs a chainset")


ChamferOption = _enum("NXOpen.Features.ChamferBuilder.ChamferOption", "SymmetricOffsets",
                      "TwoOffsets", "OffsetAndAngle")


class ChamferBuilder(_FeatureBuilder):
    kind = "ChamferBuilder"
    ChamferOption = ChamferOption
    _members = {"Option": lambda v: _is(v, ChamferOption),
                "FirstOffset": lambda v: isinstance(v, str) and float(v) > 0,
                "Tolerance": lambda v: isinstance(v, float),
                "SmartCollector": lambda v: isinstance(v, ScCollector)}

    def validate(self):
        for k in ("Option", "FirstOffset", "SmartCollector"):
            _need(k in self.__dict__, f"chamfer needs {k}")


ShellTypes = _enum("NXOpen.Features.ShellBuilder.Types", "RemoveFaces", "ShellAllFaces")


class ShellBuilder(_FeatureBuilder):
    kind = "ShellBuilder"
    Types = ShellTypes
    _members = {"Type": lambda v: _is(v, ShellTypes),
                "ReverseDirection": lambda v: isinstance(v, bool)}

    def __init__(self, part):
        super().__init__(part)
        object.__setattr__(self, "DefaultThickness", Expression())
        object.__setattr__(self, "FacesToPierce", ScCollector())

    def validate(self):
        _need("Type" in self.__dict__ and self.DefaultThickness.RightHandSide,
              "shell needs a type and a thickness")
        _need(self.FacesToPierce.rules, "shell needs faces to remove")


class SelectFeatureList:
    def __init__(self):
        self.items: list = []

    def Add(self, features):
        _need(_all(features, Feature), "SelectFeatureList.Add(Feature[])")
        _log("FeatureList.Add", len(features))
        self.items += features
        return True


SpacingType = _enum("NXOpen.GeometricUtilities.PatternSpacing.SpacingType", "Count",
                    "CountAndPitch", "CountAndSpan", "PitchAndSpan", "List")
PatternEnum = _enum("NXOpen.GeometricUtilities.PatternDefinition.PatternEnum", "Linear",
                    "Circular", "Polygon", "Spiral", "Along", "General", "Reference", "Helix")


class PatternSpacing(_Strict):
    SpacingType = SpacingType
    _members = {"SpaceType": lambda v: _is(v, SpacingType)}

    def __init__(self):
        for n in ("NCopies", "PitchDistance", "PitchAngle", "SpanDistance", "SpanAngle"):
            object.__setattr__(self, n, Expression())


class RectangularPattern(_Strict):
    _members = {"XDirection": lambda v: isinstance(v, Direction),
                "YDirection": lambda v: isinstance(v, Direction),
                "UseYDirToggle": lambda v: isinstance(v, bool)}

    def __init__(self):
        object.__setattr__(self, "XSpacing", PatternSpacing())
        object.__setattr__(self, "YSpacing", PatternSpacing())


class CircularPattern(_Strict):
    _members = {"RotationAxis": lambda v: isinstance(v, Axis)}

    def __init__(self):
        object.__setattr__(self, "AngularSpacing", PatternSpacing())


class PatternService(_Strict):
    _members = {"PatternType": lambda v: _is(v, PatternEnum)}

    def __init__(self):
        object.__setattr__(self, "RectangularDefinition", RectangularPattern())
        object.__setattr__(self, "CircularDefinition", CircularPattern())


class PatternFeatureBuilder(_FeatureBuilder):
    kind = "PatternFeatureBuilder"

    def __init__(self, part):
        super().__init__(part)
        object.__setattr__(self, "FeatureList", SelectFeatureList())
        object.__setattr__(self, "PatternService", PatternService())

    def validate(self):
        svc = self.PatternService
        _need(self.FeatureList.items and "PatternType" in svc.__dict__,
              "pattern needs seeds and a type")
        if svc.PatternType.name == "Linear":
            rect = svc.RectangularDefinition
            sp = rect.XSpacing
            _need("XDirection" in rect.__dict__ and "SpaceType" in sp.__dict__ and
                  int(sp.NCopies.RightHandSide) >= 2 and sp.PitchDistance.RightHandSide,
                  "linear pattern needs a direction, count and pitch")
        else:
            circ = svc.CircularDefinition
            sp = circ.AngularSpacing
            _need("RotationAxis" in circ.__dict__ and "SpaceType" in sp.__dict__ and
                  int(sp.NCopies.RightHandSide) >= 2 and sp.PitchAngle.RightHandSide,
                  "circular pattern needs an axis, count and pitch")


MirrorPlaneOptions = _enum("NXOpen.Features.MirrorBuilder.PlaneOptions", "Existing", "New")


class MirrorBuilder(_FeatureBuilder):
    kind = "MirrorBuilder"
    PlaneOptions = MirrorPlaneOptions
    _members = {"PlaneOption": lambda v: _is(v, MirrorPlaneOptions),
                "Plane": lambda v: isinstance(v, Plane)}

    def __init__(self, part):
        super().__init__(part)
        object.__setattr__(self, "FeatureList", SelectFeatureList())

    def validate(self):
        _need(self.FeatureList.items and "Plane" in self.__dict__, "mirror needs seeds, plane")


HoleTypes = _enum("NXOpen.Features.HolePackageBuilder.Types", "GeneralHole", "DrillSizeHole",
                  "ScrewClearanceHole", "ThreadedHole", "HoleSeries")
HoleForms = _enum("NXOpen.Features.HolePackageBuilder.HoleForms", "Simple", "Counterbored",
                  "Countersink", "Tapered")
HoleDepthLimitOptions = _enum("NXOpen.Features.HolePackageBuilder.HoleDepthLimitOptions",
                              "Value", "UntilSelected", "UntilNext", "ThroughBody")


class HolePosition:
    def __init__(self):
        self.points: list = []

    def AddSmartPoint(self, point, tolerance):
        _need(isinstance(point, Point) and isinstance(tolerance, float),
              "HolePosition.AddSmartPoint(Point, float)")
        _log("HolePosition.AddSmartPoint", point.p.xyz())
        self.points.append(point)


class HolePackageBuilder(_FeatureBuilder):
    kind, boolean = "HolePackageBuilder", True
    Types, HoleForms, HoleDepthLimitOptions = HoleTypes, HoleForms, HoleDepthLimitOptions
    _members = {"Type": lambda v: _is(v, HoleTypes), "GeneralHoleForm": lambda v: _is(v, HoleForms),
                "HoleDepthLimitOption": lambda v: _is(v, HoleDepthLimitOptions)}
    _expressions = ("GeneralSimpleHoleDiameter", "GeneralSimpleHoleDepth",
                    "GeneralCounterboreDiameter", "GeneralCounterboreDepth",
                    "GeneralCounterboreHoleDiameter", "GeneralCounterboreHoleDepth",
                    "GeneralCountersinkDiameter", "GeneralCountersinkAngle",
                    "GeneralCountersinkHoleDiameter", "GeneralCountersinkHoleDepth",
                    "GeneralTipAngle")

    def __init__(self, part):
        super().__init__(part)
        for n in self._expressions:
            object.__setattr__(self, n, Expression())
        object.__setattr__(self, "HolePosition", HolePosition())

    def validate(self):
        for k in ("Type", "GeneralHoleForm", "HoleDepthLimitOption"):
            _need(k in self.__dict__, f"hole needs {k}")
        _need(self.HolePosition.points, "hole needs positions")
        form = self.GeneralHoleForm.name
        dia = {"Simple": self.GeneralSimpleHoleDiameter,
               "Counterbored": self.GeneralCounterboreHoleDiameter,
               "Countersink": self.GeneralCountersinkHoleDiameter}[form]
        _need(dia.RightHandSide is not None, "hole diameter not set")


SplineTypes = _enum("NXOpen.Features.StudioSplineBuilderEx.Types", "ThroughPoints", "ByPoles")


class GeometricConstraintData(_Strict):
    _members = {"Point": lambda v: isinstance(v, Point)}


class ConstraintManager:
    def __init__(self):
        self.items: list = []

    def CreateGeometricConstraintData(self):
        return GeometricConstraintData()

    def Append(self, data):
        _need(isinstance(data, GeometricConstraintData), "ConstraintManager.Append(data)")
        self.items.append(data)


class StudioSplineBuilderEx(_Strict):
    Types = SplineTypes
    _members = {"Type": lambda v: _is(v, SplineTypes), "Degree": lambda v: isinstance(v, int)}

    def __init__(self):
        object.__setattr__(self, "ConstraintManager", ConstraintManager())
        object.__setattr__(self, "Curve", None)

    def Commit(self):
        _need(len(self.ConstraintManager.items) >= 2, "a spline needs two points")
        _log("StudioSplineBuilderEx.Commit", len(self.ConstraintManager.items))
        c = Curve()
        c.kind = "spline"
        object.__setattr__(self, "Curve", c)
        return Feature("StudioSpline")

    def Destroy(self):
        _log("StudioSplineBuilderEx.Destroy")


class FeatureCollection:
    def __init__(self, part):
        self.part = part
        self.made: list = []

    def _builder(self, cls, arg):
        _need(arg is None, f"Create{cls.__name__}(null): editing features is not modelled")
        _log(f"Create{cls.__name__}")
        return cls(self.part)

    def CreateExtrudeBuilder(self, f):
        return self._builder(ExtrudeBuilder, f)

    def CreateRevolveBuilder(self, f):
        return self._builder(RevolveBuilder, f)

    def CreateEdgeBlendBuilder(self, f):
        return self._builder(EdgeBlendBuilder, f)

    def CreateChamferBuilder(self, f):
        return self._builder(ChamferBuilder, f)

    def CreateShellBuilder(self, f):
        return self._builder(ShellBuilder, f)

    def CreatePatternFeatureBuilder(self, f):
        return self._builder(PatternFeatureBuilder, f)

    def CreateMirrorBuilder(self, f):
        return self._builder(MirrorBuilder, f)

    def CreateHolePackageBuilder(self, f):
        return self._builder(HolePackageBuilder, f)

    def CreateStudioSplineBuilderEx(self, obj):
        _need(obj is None, "CreateStudioSplineBuilderEx(null)")
        _log("CreateStudioSplineBuilderEx")
        return StudioSplineBuilderEx()

    def ToArray(self):
        return list(self.made)


# -- collections on the part ---------------------------------------------------------------
class _Coll:
    def __init__(self, part):
        self.part = part


class SketchCollection(_Coll):
    def CreateSketchInPlaceBuilder2(self, sketch):
        _need(sketch is None, "CreateSketchInPlaceBuilder2(null)")
        _log("CreateSketchInPlaceBuilder2")
        return SketchInPlaceBuilder()


def _update(u):
    return _is(u, SmartObject.UpdateOption)


class PlaneCollection(_Coll):
    def CreatePlane(self, origin, normal, update):
        _need(_p3(origin) and _v3(normal) and _update(update),
              "CreatePlane(Point3d, Vector3d, UpdateOption)")
        _log("CreatePlane", origin.xyz(), normal.xyz())
        return Plane()


class DirectionCollection(_Coll):
    def CreateDirection(self, origin, vector, update):
        _need(_p3(origin) and _v3(vector) and _update(update),
              "CreateDirection(Point3d, Vector3d, UpdateOption)")
        _log("CreateDirection", vector.xyz())
        return Direction(origin, vector)


class PointCollection(_Coll):
    def CreatePoint(self, p):
        _need(_p3(p), "CreatePoint(Point3d)")
        return Point(p)


class AxisCollection(_Coll):
    def CreateAxis(self, point, direction, update):
        _need(isinstance(point, Point) and isinstance(direction, Direction) and _update(update),
              "CreateAxis(Point, Direction, UpdateOption)")
        _log("CreateAxis", point.p.xyz(), direction.v.xyz())
        return Axis()


class NXMatrixCollection(_Coll):
    def Create(self, m):
        _need(isinstance(m, Matrix3x3), "NXMatrices.Create(Matrix3x3)")
        return NXMatrix()


class CurveCollection(_Coll):
    def CreateLine(self, a, b):
        _need(_p3(a) and _p3(b), "CreateLine(Point3d, Point3d)")
        c = Curve()
        c.kind = "line"
        return c

    def CreateArc(self, centre, matrix, radius, start, end):
        _need(_p3(centre) and isinstance(matrix, NXMatrix) and
              all(isinstance(x, float) for x in (radius, start, end)),
              "CreateArc(Point3d, NXMatrix, float, float, float)")
        _need(radius > 0 and end > start, "arc radius and angles")
        c = Curve()
        c.kind = "arc"
        return c


class SectionCollection(_Coll):
    def CreateSection(self, chaining, distance, angle):
        _need(all(isinstance(x, float) for x in (chaining, distance, angle)),
              "CreateSection(float, float, float)")
        return Section()


class ScCollectorCollection(_Coll):
    def CreateCollector(self):
        return ScCollector()


class Unit(NXObject):
    def __init__(self, kind):
        super().__init__()
        self.kind = kind


class UnitCollection(_Coll):
    def GetBase(self, measure):
        _need(measure in ("Area", "Volume", "Mass", "Length"), f"GetBase({measure!r})")
        return Unit(measure)


class MassProperties:
    def __init__(self, volume, com):
        self.Volume = float(volume)
        self.Centroid = Point3d(*(float(c) for c in com))


class MeasureManager(_Coll):
    def NewMassProperties(self, units, accuracy, bodies):
        _need(_all(units, Unit) and isinstance(accuracy, float) and _all(bodies, Body),
              "NewMassProperties(Unit[], float, Body[])")
        vol, com = world.mass(bodies)
        return MassProperties(vol, com)


class SaveStatus:
    def Dispose(self):
        pass


class BasePart:
    SaveComponents = _enum("NXOpen.BasePart.SaveComponents", "TrueValue", "FalseValue")
    CloseAfterSave = _enum("NXOpen.BasePart.CloseAfterSave", "TrueValue", "FalseValue")
    CloseWholeTree = _enum("NXOpen.BasePart.CloseWholeTree", "TrueValue", "FalseValue")
    CloseModified = _enum("NXOpen.BasePart.CloseModified", "UseResponses", "CloseModified",
                          "DontCloseModified")


class Part(BasePart, NXObject):
    Units = _enum("NXOpen.Part.Units", "Inches", "Millimeters")

    def __init__(self, path):
        super().__init__()
        self.path = path
        self.Bodies: list = []
        self.Features = FeatureCollection(self)
        self.Sketches, self.Planes = SketchCollection(self), PlaneCollection(self)
        self.Directions, self.Points = DirectionCollection(self), PointCollection(self)
        self.Axes, self.Curves = AxisCollection(self), CurveCollection(self)
        self.NXMatrices, self.Sections = NXMatrixCollection(self), SectionCollection(self)
        self.ScRuleFactory, self.ScCollectors = ScRuleFactory(), ScCollectorCollection(self)
        self.UnitCollection, self.MeasureManager = UnitCollection(self), MeasureManager(self)
        self.saved = self.closed = False

    def Save(self, components, close_after):
        _need(_is(components, BasePart.SaveComponents) and
              _is(close_after, BasePart.CloseAfterSave), "Part.Save(SaveComponents, Close..)")
        _log("Part.Save", self.path)
        self.saved = True
        return SaveStatus()

    def Close(self, whole_tree, modified, responses):
        _need(_is(whole_tree, BasePart.CloseWholeTree) and
              _is(modified, BasePart.CloseModified) and responses is None,
              "Part.Close(CloseWholeTree, CloseModified, None)")
        _log("Part.Close")
        self.closed = True


class PartCollection:
    def NewDisplay(self, path, units):
        _need(isinstance(path, str) and _is(units, Part.Units),
              "Parts.NewDisplay(str, Part.Units)")
        _log("Parts.NewDisplay", path)
        part = Part(path)
        world.parts.append(part)
        return part


class ImportObjectTypes(_Strict):
    _members = {"Solids": lambda v: isinstance(v, bool), "Surfaces": lambda v: isinstance(v, bool)}


ImportToOption = _enum("NXOpen.Step242Importer.ImportToOption", "WorkPart", "NewPart")


class Step242Importer(_Strict):
    ImportToOption = ImportToOption
    _members = {"InputFile": lambda v: isinstance(v, str),
                "ImportTo": lambda v: _is(v, ImportToOption),
                "FileOpenFlag": lambda v: isinstance(v, bool),
                "ProcessHoldFlag": lambda v: isinstance(v, bool)}

    def __init__(self):
        object.__setattr__(self, "ObjectTypes", ImportObjectTypes())

    def Commit(self):
        _need("InputFile" in self.__dict__, "Step242Importer needs InputFile")
        _log("Step242Importer.Commit", self.InputFile)
        world.parts[-1].Bodies.append(Body())
        return None

    def Destroy(self):
        _log("Step242Importer.Destroy")


class DexManager:
    def CreateStep242Importer(self):
        return Step242Importer()


class ListingWindow:
    def Open(self):
        pass

    def WriteLine(self, text):
        _need(isinstance(text, str), "ListingWindow.WriteLine(str)")


class Session:
    MarkVisibility = _enum("NXOpen.Session.MarkVisibility", "Visible", "Invisible",
                           "AnyVisibility")
    _the: Optional["Session"] = None

    def __init__(self):
        self.Parts, self.DexManager = PartCollection(), DexManager()
        self.ListingWindow = ListingWindow()
        self.marks: list = []

    @staticmethod
    def GetSession():
        if Session._the is None:
            Session._the = Session()
        return Session._the

    def SetUndoMark(self, visibility, name):
        _need(_is(visibility, Session.MarkVisibility) and isinstance(name, str),
              "SetUndoMark(MarkVisibility, str)")
        part = world.parts[-1]
        self.marks.append((list(part.Bodies), list(part.Features.made)))
        return len(self.marks) - 1

    def UndoToMark(self, mark, name):
        _need(isinstance(mark, int) and 0 <= mark < len(self.marks), "UndoToMark(mark, ...)")
        _log("UndoToMark", name)
        part = world.parts[-1]
        bodies, feats = self.marks[mark]
        part.Bodies[:] = bodies
        part.Features.made[:] = feats


# -- UF ------------------------------------------------------------------------------------
class _UfEval:
    def __init__(self):
        self.open: dict = {}

    def Initialize2(self, tag):
        _need(isinstance(tag, int), "Eval.Initialize2(tag)")
        ev = object()
        self.open[id(ev)] = tag
        return ev

    def EvaluateClosestPoint(self, ev, point):
        _need(id(ev) in self.open and isinstance(point, list) and len(point) == 3,
              "Eval.EvaluateClosestPoint(evaluator, double[3])")
        edge = _by_tag.get(self.open[id(ev)])
        return 0.0, list(edge.point)

    def Free(self, ev):
        _need(id(ev) in self.open, "Eval.Free on a freed evaluator")
        del self.open[id(ev)]


class _UfModl:
    def AskFaceData(self, tag):
        _need(isinstance(tag, int), "Modl.AskFaceData(tag)")
        face = _by_tag[tag]
        return 22, list(face.point), list(face.normal), list(face.box), 0.0, 0.0, 1


class UFSession:
    _the = None

    def __init__(self):
        self.Eval, self.Modl = _UfEval(), _UfModl()

    @staticmethod
    def GetUFSession():
        if UFSession._the is None:
            UFSession._the = UFSession()
        return UFSession._the


_by_tag: dict = {}
_orig_edge_init, _orig_face_init = Edge.__init__, Face.__init__


def _edge_init(self, point):
    _orig_edge_init(self, point)
    _by_tag[self.Tag] = self


def _face_init(self, point, normal, box):
    _orig_face_init(self, point, normal, box)
    _by_tag[self.Tag] = self


Edge.__init__, Face.__init__ = _edge_init, _face_init


# -- module installation -------------------------------------------------------------------
def install() -> World:
    """Put the fake NXOpen package into sys.modules (fresh world, fresh session)."""
    global world
    world = World()
    Session._the, UFSession._the = None, None
    nx = types.ModuleType("NXOpen")
    feats = types.ModuleType("NXOpen.Features")
    geo = types.ModuleType("NXOpen.GeometricUtilities")
    uf = types.ModuleType("NXOpen.UF")
    for name, obj in {"Session": Session, "Part": Part, "BasePart": BasePart,
                      "Point3d": Point3d, "Vector3d": Vector3d, "Matrix3x3": Matrix3x3,
                      "NXObject": NXObject, "SmartObject": SmartObject, "Sketch": Sketch,
                      "Section": Section, "Step242Importer": Step242Importer}.items():
        setattr(nx, name, obj)
    for name, obj in {"Feature": Feature, "HolePackage": HolePackage,
                      "ChamferBuilder": ChamferBuilder, "ShellBuilder": ShellBuilder,
                      "MirrorBuilder": MirrorBuilder, "HolePackageBuilder": HolePackageBuilder,
                      "StudioSplineBuilderEx": StudioSplineBuilderEx}.items():
        setattr(feats, name, obj)
    geo.BooleanOperation = BooleanOperation
    geo.Extend = Extend
    geo.PatternSpacing = PatternSpacing
    geo.PatternDefinition = type("PatternDefinition", (), {"PatternEnum": PatternEnum})
    uf.UFSession = UFSession
    nx.Features, nx.GeometricUtilities, nx.UF = feats, geo, uf
    sys.modules.update({"NXOpen": nx, "NXOpen.Features": feats,
                        "NXOpen.GeometricUtilities": geo, "NXOpen.UF": uf})
    return world


def uninstall() -> None:
    for m in ("NXOpen", "NXOpen.Features", "NXOpen.GeometricUtilities", "NXOpen.UF"):
        sys.modules.pop(m, None)


def run_journal(path: str) -> dict[str, Any]:
    """Execute a journal file as NX would (``__name__ == "__main__"``) under the stub."""
    with open(path, encoding="utf-8") as fh:
        code = compile(fh.read(), path, "exec")
    ns = {"__name__": "__main__", "__file__": path}
    exec(code, ns)   # noqa: S102 - the journal Chudware just wrote, against the fake API
    return ns
