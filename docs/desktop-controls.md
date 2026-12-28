# Desktop controls

## Take the guided tour

The first time Chudware opens, a short tour follows the setup page. It highlights one
part of the window at a time and visits every workspace. Use **Next** and **Back**, or
the Right and Left arrow keys. **Skip tour** or Esc closes it at any step. To see it
again, choose **File → Guided tour**.

## Find a command

Press **Ctrl+P**, or choose **Search** in the title bar, and type a name. Results include ribbon
commands, file and view actions such as Save, Undo and Isometric, and settings. SolidWorks names
work too: "extruded cut" finds Extrude Cut. Choose with the arrow keys and press **Enter**. A grayed
result cannot run yet; pressing Enter on it shows why.

## Set up the ribbon

A button with an arrow, such as **Rectangle** or **Sweep**, runs the choice you made last, also after
a restart. Choose another from the arrow.

To hide **Sheet Metal**, **Weldments** or **Surfaces**, right-click the row of tabs in the Model
workspace and clear its check mark. Command search still finds the commands of a hidden tab.

On a narrow window, the groups used least become icons first. Rest the pointer on an icon to see its
name.

## Work from the selection

Right-click part of the model for the commands that use it:

| Right-click | First in the menu |
|---|---|
| Flat face | **Sketch**, **Extrude**, **Normal To**, **Measure** |
| Curved face | **Normal To**, **Measure** |
| Edge | **Fillet**, **Chamfer**, **Measure** |
| Component in an assembly | **Mate**, **Isolate**, **Hide Component** |

**Extrude** on a flat face uses the whole face as the profile, so no sketch is needed. In the form,
**Boss** adds material away from the face and **Cut** removes it into the body.

**Isolate** hides every other component; **Exit Isolate** shows them all again. Orientation, display
style and hide/show are together under **View**, and on the toolbar above the model, which also has
**Measure**.

Press **S** over the model for a small toolbar of common commands. A part, an assembly and a sketch
each have their own set.

| Keys | Action |
|---|---|
| **Ctrl+1** to **Ctrl+7** | Front, Back, Left, Right, Top, Bottom, Isometric |
| **Ctrl+8** | Normal To; press again to flip |

Where no 3D model is showing, such as Electronics, **Ctrl** with a number switches workspace,
in the order of the title bar tabs.

## Read a simulation setup

In the **Simulate** workspace each support, load and other condition is marked on the model as soon as
you pick its face. The face is tinted, a sign shows what the condition does, and a label gives its name,
value, unit and direction. Each kind has its own sign, so you can tell them apart without the colors:

| Condition | Sign |
|---|---|
| Fixed support | Cones with a hatched ground on all sides |
| Roller or guided support | A cone on wheels in each held direction; an open double arrow in each free one |
| Force | Arrows in the direction of the force; longer for the larger of several forces |
| Pressure | Arrows square to the face with a plate on the outer end |
| Moment | An arrow that turns about its axis |
| Vibration | An open double arrow along the shaking direction |
| Fixed temperature | A ring with an equals sign |
| Heat flux, heat power | A wavy arrow into or out of the face; heat power also has a ring |
| Convection | Three waves over the face |
| Contact, bonded bodies | Two cones that meet; two plates stitched together |
| Bolt, carried mass | The outline of the bolt; a solid diamond |
| Flow in, flow out | Closed arrows; open arrows |
| Keep material, keep empty | A solid tile on the face; a cross |

- The condition that is open in the panel stands out and the others fade. Click a label to open its settings.
- A dashed line to a label means that the face is on the far side of the model.
- A label with a warning triangle says what is missing. What still stops a run is listed at the lower left.
- With a result on screen the signs move with the deformed shape. In narrow holes they are left out, so the
  stress there stays visible, and only the label points at the hole. To hide them all, clear
  **Show supports and loads** under **Viewport** in the results.
- A **Contact** study runs on two blocks the size of the part. Their outlines are what is solved.

## Keep your place while modeling

Completing a sketch entity keeps the current view. Use **Zoom to Fit** or press
**F** to frame the model again. In a feature editor, click a dimension's value
to type an exact number. Drag the separate grip for a continuous adjustment.

If a preview fails, the last successful shape can remain visible. The editor
hides the failed preview's dimension labels and blocks acceptance. Correct the
input or retry the preview before accepting. Cancel to abandon the edit.

- For a **Mid Plane**, pick two distinct parallel planes or planar faces.
  Use **Pick model faces only** when a reference plane is in front of a face you need.
- For an **Angle-Distance** chamfer, select an edge and pick the face that
  should carry the distance in **Reference Face**. Click the original side
  beside the bevel. If a later edit produces a reference warning, verify
  that the highlighted side is still the one you intended.
- When threading a cylinder, check the proposed style and size. Choose the
  style yourself if the face cannot be identified as a bore or a boss.
- To see the folded sheet after **Flatten**, right-click **Flat-Pattern** in
  the tree and choose **Suppress**. Use **Unsuppress** to return to the same
  flat pattern.
- In a drawing, switching between first-angle and third-angle projection
  preserves the sheet scale. For a point-to-point Smart Dimension, pick two
  vertices in one view and click where the label should go.

## Check a result

**Section Properties** reports cuts through the centroid. **Symmetry Check**
lets you choose a plane and offset it. Show the mirror plane to check its
position and direction. Deviation volume counts material on either side of
the comparison that the other shape lacks.

In **Interference Detection**, use **Locate** or **Locate pair** to highlight
the reported bodies. A clearance row gives the gap between them. The highlight
covers the bodies, so it cannot identify a unique pair of nearest points.

## Recover a drawing with its part

After an unexpected exit, choose **Recover** in the unsaved parts prompt.
Drawings included in the latest recovery snapshot open in tabs beside their
part. Select the drawing tab to load its sheets. Check the last edits and
save the part to keep them. This applies to embedded drawings.

## Choose the target before changing its appearance

For a multibody part, pick a face on one body and check the target shown in
the Appearance ribbon tooltip. If the selection is ambiguous, select one body
again. A ribbon preset applies directly. Inside the color editor, swatches
change the pending color. Use **Apply** to commit it or **Cancel** to discard it.

## Find a setting

| Task | Where to go |
| --- | --- |
| Change units or display quality | Settings → Document |
| Switch, add or delete configurations | File → View → Design Table |
| Choose the Light or Dark theme | Settings → Appearance, or File → View |
| Make text, icons and panels larger or smaller | Settings → Appearance → UI scale |
| Choose the workspace folder | Settings → Workspace |
| Manage Box sync | Settings → Integrations |
| Check the CAD engine connection, repair the local runtime or open the profiler | Settings → Diagnostics |
| Find the first part tutorial, local quick reference or provider settings | File → AI Help |

Under **Settings → Appearance → Brand mark**, **System** follows the desktop
animation preference where available. Choose **Still** to stop the brand
animation or **Animate** to keep it moving. Under **Liquid Glass**, type a
value in the field next to **Opacity** or focus its track. Left and Right
adjust opacity by 0.01×. Home and End select 0.25× and 2.00×.

## Read a crowded board, sketch or drawing

PCB references stay beside their footprints. When the view is crowded, hover a
part to read its reference, value, side and package. Hover a pad for its number
and net. Double-click to magnify that area three times, scroll for finer zoom,
and use Zoom to Fit to return to the whole board.

Sketches place overall dimensions outside the profile when there is room.
Values can shift clear of geometry with a short leader, including on dimensions
you have positioned. Drag or double-click the value as usual. The display offset
does not change the saved placement or the constraint.

Drawings group new diameter callouts beside the view and keep the same placement
in exports. Double-click inside a view to inspect it, use Fit for the full sheet,
or hover small text to read it at UI size. Double-click a dimension to edit it.

For a board preview, ask the copilot for a top or bottom view. Where there is
room, colored outlines link example parts to enlarged views of nearby passives
or numbered pad maps. Counts describe matching pad layouts on the same side
and at the same rotation. Check the actual connections for each instance.
For example, `render_part(doc_id=board_id, target="U1")` shows that part's
pad map, board location and net assignments. Omit the view to use its mounting
side. The bottom view looks up at the board from below.
