# Desktop controls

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
| Change units, display quality or configurations | Settings → Document |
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
