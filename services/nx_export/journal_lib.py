# --- Chudware NX journal library (services/nx_export/journal_lib.py) -----------------------
# This file is copied verbatim into every journal services.nx_export.journal writes; it is not
# imported by Chudware itself. Every NXOpen call the journal makes is in here, so a fix for one
# NX release goes in one place.
#
# NOT YET RUN IN REAL SIEMENS NX. The calls follow the NXOpen Python API as recorded journals
# use it (builders from workPart.Features, sections from feature-curve rules, ScCollectors) and
# are checked against a recording stub in the Chudware tests, not against NX. Any call NX
# refuses is caught: the journal then imports Chudware's exact solid from the STEP file beside
# it, so the part it saves is never wrong geometry.
#
# Coordinates are Chudware's and NX's absolute frame (millimetres, Z up): no axis change.

import json
import math
import os
import sys
import traceback

import NXOpen
import NXOpen.Features
import NXOpen.GeometricUtilities
import NXOpen.UF

VOLUME_RTOL = 1e-4      # the same tolerances as the SolidWorks macro (services/sw_export)
COM_TOL_MM = 1e-2
CLOSE_FACTOR = 100.0    # "close": within 100 x the tolerances (a kernel difference, not a
                        # modelling one); a rebuild further off than that is replaced
PICK_TOL_MM = 0.05      # an edge or face selected by a point must pass this close to it
PLANAR = 22             # UF_MODL_ask_face_data type of a planar face


def _here():
    path = globals().get("__file__") or (sys.argv[0] if sys.argv and sys.argv[0] else ".")
    return os.path.dirname(os.path.abspath(path))


def _sub(a, b):
    return [a[0] - b[0], a[1] - b[1], a[2] - b[2]]


def _dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def _cross(a, b):
    return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]


def _unit(v):
    n = math.sqrt(_dot(v, v))
    return [x / n for x in v]


def _num(x):
    """An NX expression right-hand side for a millimetre or degree value."""
    return repr(round(float(x), 12))


def arc_frame(p1, pm, p2):
    """The circle through p1, pm, p2: (centre, x axis, y axis, radius, sweep radians), with
    the arc running counter-clockwise about x cross y from p1 (angle 0) through pm to p2."""
    a, b = _sub(pm, p1), _sub(p2, p1)
    n = _cross(a, b)
    nn = _dot(n, n)
    if nn < 1e-18:
        raise ValueError("arc points are collinear")
    bn, na = _cross(b, n), _cross(n, a)
    c = [p1[i] + (_dot(a, a) * bn[i] + _dot(b, b) * na[i]) / (2 * nn) for i in range(3)]
    r = math.sqrt(_dot(_sub(p1, c), _sub(p1, c)))
    z = _unit(n)
    x = _unit(_sub(p1, c))
    y = _cross(z, x)

    def ang(q):
        d = _sub(q, c)
        return math.atan2(_dot(d, y), _dot(d, x)) % (2 * math.pi)
    sweep = ang(p2) or 2 * math.pi
    return c, x, y, r, sweep


class StepFailed(Exception):
    pass


class Build:
    """Builds one Chudware part as NX features in a new millimetre part."""

    def __init__(self, stem, name, fallback, expected, feature_steps):
        self.stem, self.name, self.fallback = stem, name, fallback
        self.expected = expected
        self.feature_steps = feature_steps   # Chudware features this journal rebuilds
        self.folder = _here()
        self.prt = os.path.join(self.folder, stem + ".prt")
        self.session = NXOpen.Session.GetSession()
        self.uf = NXOpen.UF.UFSession.GetUFSession()
        self.part = None
        self.sketches = {}    # sketch name -> {"sketch", "feature", "axis", "origin"}
        self.features = {}    # Chudware feature name -> NX feature (pattern / mirror seeds)
        self.bodies = {}      # Chudware body key (owning feature id) -> NX body
        self.current = None   # the body a cut without a target subtracts from
        self.built = 0
        self.log = []

    # -- part ------------------------------------------------------------------------------
    def new_part(self):
        if os.path.exists(self.prt):
            os.remove(self.prt)   # this journal's own output from an earlier run
        self.part = self.session.Parts.NewDisplay(self.prt, NXOpen.Part.Units.Millimeters)

    def say(self, text):
        self.log.append(text)
        try:
            lw = self.session.ListingWindow
            lw.Open()
            lw.WriteLine(text)
        except Exception:  # noqa: BLE001 - a listing window is a nicety
            pass

    def _p(self, p):
        return NXOpen.Point3d(float(p[0]), float(p[1]), float(p[2]))

    def _v(self, v):
        return NXOpen.Vector3d(float(v[0]), float(v[1]), float(v[2]))

    def _direction(self, origin, vector):
        return self.part.Directions.CreateDirection(
            self._p(origin), self._v(vector), NXOpen.SmartObject.UpdateOption.WithinModeling)

    def _plane(self, origin, normal):
        return self.part.Planes.CreatePlane(
            self._p(origin), self._v(normal), NXOpen.SmartObject.UpdateOption.WithinModeling)

    def _axis(self, origin, vector):
        point = self.part.Points.CreatePoint(self._p(origin))
        return self.part.Axes.CreateAxis(point, self._direction(origin, vector),
                                         NXOpen.SmartObject.UpdateOption.WithinModeling)

    def _mark(self, label):
        return self.session.SetUndoMark(NXOpen.Session.MarkVisibility.Invisible, label)

    # -- bodies ----------------------------------------------------------------------------
    def solids(self):
        return [b for b in self.part.Bodies if b.IsSolidBody]

    def _alive(self, body):
        return body is not None and any(b is body for b in self.solids())

    def target(self, key):
        """The NX body for a Chudware body key ("f3", "f3#2"), else the current body."""
        if key:
            body = self.bodies.get(key) or self.bodies.get(key.split("#", 1)[0])
            if not self._alive(body):
                raise StepFailed("body %s is not in the part" % key)
            return body
        if self._alive(self.current):
            return self.current
        solids = self.solids()
        if not solids:
            raise StepFailed("there is no body to cut")
        return solids[-1]

    def _track(self, fid, before, feature):
        """Name the bodies a feature added after it; it modified the current one otherwise."""
        new = [b for b in self.solids() if not any(b is o for o in before)]
        for k, body in enumerate(new):
            self.bodies[fid if k == 0 else "%s#%d" % (fid, k + 1)] = body
        if new:
            self.current = new[0]
        try:
            bodies = feature.GetBodies()
        except Exception:  # noqa: BLE001
            bodies = []
        if not new and bodies:
            self.current = bodies[0]

    def _commit(self, fid, name, make, mode="none", target=None):
        """Commit the builder ``make()`` returns with the engine's body policy, as one NX
        feature named ``name``. A merge tries Unite with every body, then with each body on its
        own, then a new body (the engine fuses into the bodies it touches)."""
        bt = NXOpen.GeometricUtilities.BooleanOperation.BooleanType
        options = [None]
        if mode == "cut":
            options = [("Subtract", [self.target(target)])]
        elif mode == "merge" and self.solids():
            solids = self.solids()
            options = [("Unite", solids)] + ([("Unite", [b]) for b in solids]
                                             if len(solids) > 1 else []) + [("Create", [])]
        elif mode in ("new", "merge"):
            options = [("Create", [])]
        before = self.solids()
        last = None
        for opt in options:
            mark = self._mark(name)
            builder = make()
            try:
                if opt is not None:
                    builder.BooleanOperation.Type = getattr(bt, opt[0])
                    if opt[1]:
                        builder.BooleanOperation.SetTargetBodies(opt[1])
                feature = builder.CommitFeature()
            except Exception as e:  # noqa: BLE001 - try the next body policy
                last = e
                builder.Destroy()
                self.session.UndoToMark(mark, name)
                continue
            builder.Destroy()
            feature.SetName(name)
            self.features[name] = feature
            self._track(fid, before, feature)
            return feature
        raise StepFailed("NX refused %s: %s" % (name, last))

    # -- sketches --------------------------------------------------------------------------
    def sketch(self, name, origin, normal, curves, axis=None):
        """A sketch on a plane through ``origin`` with ``normal``. ``curves``: ("line", p1, p2),
        ("arc", p1, pm, p2), ("circle", centre, radius), ("spline", [points]); ``axis``: the
        sketch's centerline (p1, p2), kept for a revolve rather than drawn."""
        sb = self.part.Sketches.CreateSketchInPlaceBuilder2(NXOpen.Sketch.Null)
        sb.PlaneReference = self._plane(origin, normal)
        sk = sb.Commit()
        sb.Destroy()
        sk.Activate(NXOpen.Sketch.ViewReorient.FalseValue)
        try:
            for c in curves:
                sk.AddGeometry(self._curve(c, normal),
                               NXOpen.Sketch.InferConstraintsOption.InferNoConstraints)
        finally:
            sk.Deactivate(NXOpen.Sketch.ViewReorient.FalseValue,
                          NXOpen.Sketch.UpdateLevel.Model)
        sk.Feature.SetName(name)
        self.sketches[name] = {"sketch": sk, "feature": sk.Feature, "axis": axis,
                               "origin": list(origin), "normal": list(normal)}

    def _matrix(self, x, y, z):
        m = NXOpen.Matrix3x3()
        m.Xx, m.Xy, m.Xz = x
        m.Yx, m.Yy, m.Yz = y
        m.Zx, m.Zy, m.Zz = z
        return self.part.NXMatrices.Create(m)

    def _curve(self, c, normal):
        kind = c[0]
        if kind == "line":
            return self.part.Curves.CreateLine(self._p(c[1]), self._p(c[2]))
        if kind == "arc":
            centre, x, y, r, sweep = arc_frame(c[1], c[2], c[3])
            return self.part.Curves.CreateArc(self._p(centre), self._matrix(x, y, _cross(x, y)),
                                              r, 0.0, sweep)
        if kind == "circle":
            z = _unit(normal)
            x = _unit(_cross([0.0, 0.0, 1.0], z) if abs(z[2]) < 0.9 else
                      _cross([1.0, 0.0, 0.0], z))
            y = _cross(z, x)
            return self.part.Curves.CreateArc(self._p(c[1]), self._matrix(x, y, z), float(c[2]),
                                              0.0, 2 * math.pi)
        if kind == "spline":
            sb = self.part.Features.CreateStudioSplineBuilderEx(NXOpen.NXObject.Null)
            try:
                sb.Type = NXOpen.Features.StudioSplineBuilderEx.Types.ThroughPoints
                sb.Degree = 3
                for q in c[1]:
                    gc = sb.ConstraintManager.CreateGeometricConstraintData()
                    gc.Point = self.part.Points.CreatePoint(self._p(q))
                    sb.ConstraintManager.Append(gc)
                sb.Commit()
                return sb.Curve
            finally:
                sb.Destroy()
        raise StepFailed("sketch curve %r has no NX export" % kind)

    def _section(self, sketch):
        rec = self.sketches[sketch]
        sec = self.part.Sections.CreateSection(0.0095, 0.01, 0.5)
        sec.AllowSelfIntersection(True)
        rule = self.part.ScRuleFactory.CreateRuleCurveFeature([rec["feature"]])
        sec.AddToSection([rule], NXOpen.NXObject.Null, NXOpen.NXObject.Null,
                         NXOpen.NXObject.Null, self._p(rec["origin"]), NXOpen.Section.Mode.Create,
                         False)
        return sec

    # -- solids ----------------------------------------------------------------------------
    def _volume(self, bodies):
        if not bodies:
            return 0.0
        return float(self._mass(bodies).Volume)

    def extrude(self, fid, name, sketch, direction, start, end, mode, target=None,
                flip_if_empty=False):
        """Extrude ``sketch`` along ``direction`` from ``start`` to ``end`` (mm along it, or
        "through_all"). ``flip_if_empty``: a plain blind cut that removes nothing is rebuilt the
        other way, as the engine does (a sketch on a face extrudes out of the body)."""
        ext = NXOpen.GeometricUtilities.Extend.ExtendType

        def make(sign=1.0):
            eb = self.part.Features.CreateExtrudeBuilder(NXOpen.Features.Feature.Null)
            eb.Section = self._section(sketch)
            eb.DistanceTolerance = 0.01
            eb.Direction = self._direction(self.sketches[sketch]["origin"],
                                           [sign * x for x in direction])
            for lim, val in ((eb.Limits.StartExtend, start), (eb.Limits.EndExtend, end)):
                if val == "through_all":
                    lim.TrimType = ext.ThroughAll
                else:
                    lim.TrimType = ext.Value
                    lim.Value.RightHandSide = _num(val)
            return eb
        before = self._volume([self.target(target)]) if flip_if_empty else None
        mark = self._mark(name) if flip_if_empty else None
        feature = self._commit(fid, name, make, mode, target)
        if flip_if_empty:
            if abs(self._volume([self.target(target)]) - before) <= 1e-9 * max(before, 1.0):
                self.session.UndoToMark(mark, name)
                self.say("%s removed nothing: cut the other way" % name)
                feature = self._commit(fid, name, lambda: make(-1.0), mode, target)
        return feature

    def revolve(self, fid, name, sketch, angle, reverse, mode, target=None):
        axis = self.sketches[sketch]["axis"]
        if axis is None:
            raise StepFailed("%s: its sketch has no centerline" % name)
        d = _sub(axis[1], axis[0])
        if reverse:
            d = [-x for x in d]

        def make():
            rb = self.part.Features.CreateRevolveBuilder(NXOpen.Features.Feature.Null)
            rb.Section = self._section(sketch)
            rb.Axis = self._axis(axis[0], d)
            rb.Limits.StartExtend.Value.RightHandSide = "0"
            rb.Limits.EndExtend.Value.RightHandSide = _num(angle)
            return rb
        return self._commit(fid, name, make, mode, target)

    # -- picking ---------------------------------------------------------------------------
    def _edge_distance(self, edge, p):
        ev = self.uf.Eval.Initialize2(edge.Tag)
        try:
            _parm, q = self.uf.Eval.EvaluateClosestPoint(ev, [float(x) for x in p])
        finally:
            self.uf.Eval.Free(ev)
        d = _sub(q, p)
        return math.sqrt(_dot(d, d))

    def edges_near(self, points):
        edges = [e for b in self.solids() for e in b.GetEdges()]
        out = []
        for p in points:
            scored = [(self._edge_distance(e, p), k) for k, e in enumerate(edges)]
            d, k = min(scored) if scored else (None, None)
            if d is None or d > PICK_TOL_MM:
                raise StepFailed("no edge at %s" % (list(p),))
            if not any(edges[k] is e for e in out):
                out.append(edges[k])
        return out

    def _planar_faces(self):
        for b in self.solids():
            for face in b.GetFaces():
                kind, point, normal, box, _r, _rd, sense = self.uf.Modl.AskFaceData(face.Tag)
                if kind == PLANAR:
                    n = [x * (-1.0 if sense == -1 else 1.0) for x in normal]
                    yield face, list(point), _unit(n), list(box)

    def face_at(self, point):
        """The planar face through ``point`` (within PICK_TOL_MM, inside its box)."""
        for face, q, n, box in self._planar_faces():
            if abs(_dot(_sub(point, q), n)) <= PICK_TOL_MM and all(
                    box[i] - PICK_TOL_MM <= point[i] <= box[i + 3] + PICK_TOL_MM
                    for i in range(3)):
                return face
        raise StepFailed("no face at %s" % (list(point),))

    def face_facing(self, normal):
        """The outermost planar face whose outward normal is ``normal`` (a side query)."""
        hits = [(_dot(q, normal), face) for face, q, n, _box in self._planar_faces()
                if _dot(n, normal) > 1.0 - 1e-9]
        if not hits:
            raise StepFailed("no face facing %s" % (list(normal),))
        return max(hits, key=lambda h: h[0])[1]

    def _collector(self, rule):
        sc = self.part.ScCollectors.CreateCollector()
        sc.ReplaceRules([rule], False)
        return sc

    # -- dress-ups -------------------------------------------------------------------------
    def blend(self, fid, name, radius, points):
        edges = self.edges_near(points)

        def make():
            bb = self.part.Features.CreateEdgeBlendBuilder(NXOpen.Features.Feature.Null)
            bb.Tolerance = 0.01
            bb.AddChainset(self._collector(self.part.ScRuleFactory.CreateRuleEdgeDumb(edges)),
                           _num(radius))
            return bb
        return self._commit(fid, name, make)

    def chamfer(self, fid, name, distance, points):
        edges = self.edges_near(points)

        def make():
            cb = self.part.Features.CreateChamferBuilder(NXOpen.Features.Feature.Null)
            cb.Option = NXOpen.Features.ChamferBuilder.ChamferOption.SymmetricOffsets
            cb.FirstOffset = _num(distance)
            cb.Tolerance = 0.01
            cb.SmartCollector = self._collector(
                self.part.ScRuleFactory.CreateRuleEdgeDumb(edges))
            return cb
        return self._commit(fid, name, make)

    def shell(self, fid, name, thickness, outward, at=(), facing=()):
        faces = [self.face_at(p) for p in at] + [self.face_facing(n) for n in facing]

        def make():
            sb = self.part.Features.CreateShellBuilder(NXOpen.Features.Feature.Null)
            sb.Type = NXOpen.Features.ShellBuilder.Types.RemoveFaces
            sb.DefaultThickness.RightHandSide = _num(thickness)
            sb.ReverseDirection = bool(outward)
            sb.FacesToPierce.ReplaceRules([self.part.ScRuleFactory.CreateRuleFaceDumb(faces)],
                                          False)
            return sb
        return self._commit(fid, name, make)

    # -- patterns --------------------------------------------------------------------------
    def _seeds(self, seeds):
        missing = [s for s in seeds if s not in self.features]
        if missing:
            raise StepFailed("pattern seed %s was not built" % ", ".join(missing))
        return [self.features[s] for s in seeds]

    def linear_pattern(self, fid, name, seeds, dirs):
        """``dirs``: [(direction, count with the seed, spacing mm)], one or two."""
        feats = self._seeds(seeds)
        sp = NXOpen.GeometricUtilities.PatternSpacing.SpacingType

        def make():
            pb = self.part.Features.CreatePatternFeatureBuilder(NXOpen.Features.Feature.Null)
            pb.FeatureList.Add(feats)
            svc = pb.PatternService
            svc.PatternType = NXOpen.GeometricUtilities.PatternDefinition.PatternEnum.Linear
            rect = svc.RectangularDefinition
            for k, (d, count, pitch) in enumerate(dirs):
                if k == 0:
                    rect.XDirection = self._direction([0.0, 0.0, 0.0], d)
                    spacing = rect.XSpacing
                else:
                    rect.UseYDirToggle = True
                    rect.YDirection = self._direction([0.0, 0.0, 0.0], d)
                    spacing = rect.YSpacing
                spacing.SpaceType = sp.CountAndPitch
                spacing.NCopies.RightHandSide = str(int(count))
                spacing.PitchDistance.RightHandSide = _num(pitch)
            return pb
        return self._commit(fid, name, make)

    def circular_pattern(self, fid, name, seeds, origin, axis, count, pitch_deg):
        feats = self._seeds(seeds)
        sp = NXOpen.GeometricUtilities.PatternSpacing.SpacingType

        def make():
            pb = self.part.Features.CreatePatternFeatureBuilder(NXOpen.Features.Feature.Null)
            pb.FeatureList.Add(feats)
            svc = pb.PatternService
            svc.PatternType = NXOpen.GeometricUtilities.PatternDefinition.PatternEnum.Circular
            circ = svc.CircularDefinition
            circ.RotationAxis = self._axis(origin, axis)
            circ.AngularSpacing.SpaceType = sp.CountAndPitch
            circ.AngularSpacing.NCopies.RightHandSide = str(int(count))
            circ.AngularSpacing.PitchAngle.RightHandSide = _num(pitch_deg)
            return pb
        return self._commit(fid, name, make)

    def mirror(self, fid, name, seeds, origin, normal):
        feats = self._seeds(seeds)

        def make():
            mb = self.part.Features.CreateMirrorBuilder(NXOpen.Features.Feature.Null)
            mb.FeatureList.Add(feats)
            mb.PlaneOption = NXOpen.Features.MirrorBuilder.PlaneOptions.New
            mb.Plane = self._plane(origin, normal)
            return mb
        return self._commit(fid, name, make)

    def hole(self, fid, name, form, diameter, points, end, depth=None, tip_angle=0.0,
             cbore=None, csink=None, target=None):
        """General holes at ``points`` (each on the face it enters; NX drills normal to it).
        ``form``: "simple", "cbore" (cbore=(diameter, depth)) or "csink" (csink=(diameter at
        the face, included angle))."""
        hpb = NXOpen.Features.HolePackageBuilder

        def make():
            hb = self.part.Features.CreateHolePackageBuilder(NXOpen.Features.HolePackage.Null)
            hb.Type = hpb.Types.GeneralHole
            if form == "cbore":
                hb.GeneralHoleForm = hpb.HoleForms.Counterbored
                hb.GeneralCounterboreDiameter.RightHandSide = _num(cbore[0])
                hb.GeneralCounterboreDepth.RightHandSide = _num(cbore[1])
                dia, dep = hb.GeneralCounterboreHoleDiameter, hb.GeneralCounterboreHoleDepth
            elif form == "csink":
                hb.GeneralHoleForm = hpb.HoleForms.Countersink
                hb.GeneralCountersinkDiameter.RightHandSide = _num(csink[0])
                hb.GeneralCountersinkAngle.RightHandSide = _num(csink[1])
                dia, dep = hb.GeneralCountersinkHoleDiameter, hb.GeneralCountersinkHoleDepth
            else:
                hb.GeneralHoleForm = hpb.HoleForms.Simple
                dia, dep = hb.GeneralSimpleHoleDiameter, hb.GeneralSimpleHoleDepth
            dia.RightHandSide = _num(diameter)
            if end == "through_all":
                hb.HoleDepthLimitOption = hpb.HoleDepthLimitOptions.ThroughBody
            else:
                hb.HoleDepthLimitOption = hpb.HoleDepthLimitOptions.Value
                dep.RightHandSide = _num(depth)
                hb.GeneralTipAngle.RightHandSide = _num(tip_angle)
            for p in points:
                hb.HolePosition.AddSmartPoint(self.part.Points.CreatePoint(self._p(p)), 0.001)
            return hb
        return self._commit(fid, name, make, "cut", target)

    # -- checking and saving ---------------------------------------------------------------
    def _mass(self, bodies):
        units = [self.part.UnitCollection.GetBase(k) for k in ("Area", "Volume", "Mass",
                                                                 "Length")]
        return self.part.MeasureManager.NewMassProperties(units, 0.999, bodies)

    def measure(self):
        solids = self.solids()
        if not solids:
            return {"volume_mm3": 0.0, "com_mm": None, "body_count": 0}
        mp = self._mass(solids)
        c = mp.Centroid
        return {"volume_mm3": float(mp.Volume), "com_mm": [float(c.X), float(c.Y), float(c.Z)],
                "body_count": len(solids)}

    def compare(self, got):
        """Checks as services.sw_export.com_build.verify makes them: volume, centre of mass and
        body count against Chudware's, and the "close" verdict (100 x the tolerances)."""
        exp = self.expected
        checks, close = {}, True
        ev, vol = exp.get("volume_mm3"), got.get("volume_mm3")
        if ev is None:
            return {"verified": None, "close": None, "checks": {}}
        dv = abs(vol - ev) / max(abs(ev), 1e-9)
        got["volume_rel_error"] = dv
        checks["volume"] = dv <= VOLUME_RTOL
        close = close and dv <= VOLUME_RTOL * CLOSE_FACTOR
        ec, com = exp.get("com_mm"), got.get("com_mm")
        if ec and com:
            dc = max(abs(com[i] - ec[i]) for i in range(3))
            got["com_error_mm"] = dc
            checks["centre_of_mass"] = dc <= COM_TOL_MM
            close = close and dc <= COM_TOL_MM * CLOSE_FACTOR
        if exp.get("body_count") is not None:
            checks["body_count"] = got.get("body_count") == exp["body_count"]
        return {"verified": all(checks.values()), "close": close, "checks": checks}

    def body_fallback(self, reason):
        """Replace whatever was built with Chudware's exact solid (STEP beside the journal)."""
        self.say("feature rebuild abandoned: %s" % reason)
        step = os.path.join(self.folder, self.fallback) if self.fallback else ""
        if not step or not os.path.isfile(step):
            raise StepFailed("%s; and the exact solid %s is not beside the journal"
                             % (reason, self.fallback or "(none)"))
        if self.part is not None:
            self.part.Close(NXOpen.BasePart.CloseWholeTree.TrueValue,
                            NXOpen.BasePart.CloseModified.CloseModified, None)
        self.new_part()
        imp = self.session.DexManager.CreateStep242Importer()
        try:
            imp.InputFile = step
            imp.ImportTo = NXOpen.Step242Importer.ImportToOption.WorkPart
            imp.ObjectTypes.Solids = True
            imp.ObjectTypes.Surfaces = True
            imp.FileOpenFlag = False
            imp.ProcessHoldFlag = True
            imp.Commit()
        finally:
            imp.Destroy()

    def report(self, fidelity, error=None, failed_step=None):
        got = self.measure()
        verdict = self.compare(got)
        rep = {"ok": True, "fidelity": fidelity,
               "part": self.prt, "built_features": self.built,
               "expected_features": self.feature_steps,
               "nx_feature_count": len(self.part.Features.ToArray()),
               **got, **verdict, "expected": self.expected}
        if error:
            rep["feature_error"] = error
            rep["failed_step"] = failed_step
        return rep

    def save(self):
        status = self.part.Save(NXOpen.BasePart.SaveComponents.TrueValue,
                                NXOpen.BasePart.CloseAfterSave.FalseValue)
        try:
            status.Dispose()
        except Exception:  # noqa: BLE001
            pass

    def write_report(self, rep):
        path = os.path.join(self.folder, self.stem + ".report.json")
        with open(path, "w", encoding="utf-8") as fh:
            json.dump(rep, fh, indent=2, sort_keys=True)
        self.say("Chudware check: %s (%s), report %s"
                 % ("verified" if rep.get("verified") else "NOT verified", rep["fidelity"], path))
        return rep

    def run(self, steps, body_only=None):
        """Run every (label, step) in order. A step NX refuses ends the feature rebuild: the
        exact solid is imported instead, and a rebuild that does not come close to Chudware's
        mass properties is replaced the same way. ``body_only``: why Chudware sent only the
        exact solid (some feature has no NX export yet)."""
        if body_only:
            return self._fall_back(body_only, "exact solid")
        self.new_part()
        for label, step in steps:
            try:
                step(self)
            except Exception as e:  # noqa: BLE001 - every failure falls back to the exact body
                self.say(traceback.format_exc())
                return self._fall_back("%s: %s" % (label, e), label)
            if not label.startswith("sketch "):
                self.built += 1
        rep = self.report("feature_tree")
        if rep.get("close") is False:
            return self._fall_back("the feature rebuild does not match the Chudware part (%s)"
                                   % ", ".join(k for k, ok in rep["checks"].items() if not ok),
                                   "verify")
        self.save()
        return self.write_report(rep)

    def _fall_back(self, why, label):
        try:
            self.body_fallback(why)
        except Exception as e:  # noqa: BLE001
            return self.write_report({"ok": False, "fidelity": "failed", "error": str(e),
                                      "failed_step": label, "built_features": self.built})
        self.save()
        return self.write_report(self.report("imported_body", why, label))
# --- end of the Chudware NX journal library ------------------------------------------------
