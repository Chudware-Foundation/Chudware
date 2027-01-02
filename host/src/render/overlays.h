// Pick overlays (C15): re-draws the hovered and selected topology over the studio-shaded viewport
// with a hover-highlight / selection-highlight color and a slight depth bias so the highlight sits
// on top of the shaded surface without z-fighting. Owns its own GPU buffers built from the same
// DocMesh as the id pass, so highlight geometry is pixel-identical to what was picked.
//
// Colors are wired from the theme roles (palette.hoverHighlight / selectionHighlight) via
// setColors() in app.cpp; the defaults below only cover the frames before that call. GL-owning.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "aicm_loader.h"
#include "buffer_batch.h"
#include "id_pass.h"
#include "../renderer.h"

namespace render {

class Overlays {
public:
    // Requires a current GL context; shader programs are linked before the first frame.
    Overlays();
    ~Overlays();

    // (Re)build GPU buffers from the document tessellation. Requires a current GL context.
    // `shared`, when given, has just been set from the same document: the highlights draw from its
    // buffers instead of uploading the geometry again. Its next setDoc() must be followed by one
    // here.
    bool setDoc(const DocMesh& doc, std::string& err, const IdPass* shared = nullptr);
    // Goes up with every setDoc: the same face keys may now stand for other geometry.
    uint64_t docGeneration() const { return docGeneration_; }

    // Highlight colors (RGBA, 0..1). hover = the single hovered item; selection = the picked set;
    // feature = the C37-C feature-highlight wash (nullptr keeps the current value — callers that
    // predate the third role compile unchanged).
    void setColors(const float hover[4], const float selection[4], const float feature[4] = nullptr);
    void setSectionClip(int count, const float normals[3][3], const float offsets[3]);

    // Screen-space width multiplier applied to every glLineWidth/glPointSize below. All overlay
    // batches draw into the renderer's supersampled FBO, so requested widths must be scaled by the
    // supersample factor (Renderer::supersample(), 3x) — and by ui::uiScale for HiDPI — to land at
    // the authored on-screen size after the downsample, matching the renderer's own feature edges.
    // Defaults to the supersample factor so widths are correct even before the caller wires uiScale.
    void setWidthScale(float s) { widthScale_ = s > 0.1f ? s : 1.0f; }

    // Draw the hovered item (pass an invalid PickHit to draw nothing) and every item in `sel`,
    // using the camera from the matching shaded frame. Renders into the currently-bound FBO
    // (the Renderer's color target) — call right after Renderer::renderOrbit and before the
    // texture is presented. Faces draw as a translucent wash; edges/verts as bright lines/points.
    void draw(const Renderer::CameraXform& cam, const PickHit& hover,
              const std::vector<PickHit>& sel);

    // C37-C: draw a set of faces with the feature-highlight tint (slightly dimmer than selection).
    // Keys are (body_id<<32)|face_id matching st.featureHighlightFaces. Stale keys are silently
    // skipped. Zero-cost when the vector is empty.
    void drawFeatureHighlight(const Renderer::CameraXform& cam,
                              const std::vector<uint64_t>& faceKeys);
    // Same, but with an explicit RGBA wash colour — used by the simulation previews to paint fixture
    // faces (green) and load faces (red) at once. `rgba` is a 4-float pointer.
    void drawFaceWash(const Renderer::CameraXform& cam,
                      const std::vector<uint64_t>& faceKeys, const float rgba[4]);

    // Wash EVERY face of one body with an explicit RGBA (interference view body tints). Uses the
    // body's precomputed face ranges; no-op if the body isn't tessellated.
    void drawBodyWash(const Renderer::CameraXform& cam, uint32_t bodyId, const float rgba[4]);

    // Draw a flat batch of world-space line segments (flat [x0,y0,z0, x1,y1,z1, …] — every 2 verts is
    // one GL_LINES segment), biased slightly over the shaded surface. Used by the simulation module to
    // draw the mesh-preview wireframe and the fixture/load/pressure indicator arrows. No-op when empty.
    // `lineWidth` is the final on-screen width; widthScale_ (supersample x uiScale) is applied inside.
    void drawSegments(const Renderer::CameraXform& cam, const std::vector<float>& xyz,
                      const float rgba[4], float lineWidth = 2.0f, bool overSurface = true);
    // CAM path batch: upload the original segment buffer once, then issue GL range draws for the
    // completed prefix and pending suffix selected by the parallel per-segment end-time array.
    // Each range gets a subtle translucent glow under its core line. When progressActive is false,
    // the whole batch is treated as complete. Paths stay depth-tested and section-clipped.
    void drawCamSegments(const Renderer::CameraXform& cam, const std::vector<float>& xyz,
                         const std::vector<float>& endTimes, double playTime,
                         bool progressActive, const float rgba[4], float lineWidth);
    // Scope the classified path/direction draws to a producer generation. The generation changes
    // whenever any backplot vector is rebuilt, including in-place rebuilds at the same capacity.
    void beginCamFrame(uint64_t generation);
    void endCamFrame();

    // Fixed GPU geometry translated to the current CAM tool pose in the shader. The cutter and
    // spindle are separate opacity tiers so the marker stays legible without rebuilding triangle
    // soup (or allocating) on each animation frame.
    void drawCamToolMarker(const Renderer::CameraXform& cam, const float position[3],
                           const float rgba[4]);


    // Draw a flat batch of world-space triangles (flat [x,y,z] * 3 per triangle) through the same
    // clip-aware flat-color shader. Used for the solid arrowhead cones + fixture glyphs of the
    // simulation previews — the supersampled resolve anti-aliases the silhouettes for free.
    void drawTriangles(const Renderer::CameraXform& cam, const std::vector<float>& xyz,
                       const float rgba[4], bool overSurface = true);

    // Persistent simulation geometry. beginSimulationFrame scopes the cache to the active
    // document and SimManager geometry generation; a scope/generation change releases every old
    // batch before any new draw. batchKey is a caller-stable identity for one logical source batch.
    // sourceRevision=0 compares an exact retained payload after a cheap pointer/size/sample check;
    // non-zero revisions avoid scanning SimManager's already-versioned mesh/result caches.
    void beginSimulationFrame(uint64_t generation, uint64_t documentScope);
    void drawSimulationSegments(const Renderer::CameraXform& cam, uint64_t batchKey,
                                const std::vector<float>& xyz, const float rgba[4],
                                float lineWidth = 2.0f, bool overSurface = true,
                                uint64_t sourceRevision = 0);
    // While on, drawSimulationSegments draws only where the model hides the lines.
    void setBehindModel(bool on) { behindModel_ = on; }
    void drawSimulationTriangles(const Renderer::CameraXform& cam, uint64_t batchKey,
                                 const std::vector<float>& xyz, const float rgba[4],
                                 bool overSurface = true, uint64_t sourceRevision = 0);
    // Shaded, two-sided simulation solids. Positions/normals and optional RGB are retained per
    // batch/revision; opaque solids write depth, translucent previews blend without writing it.
    // `scale` is the place of each vertex on the result scale (0..1, below 0 = its RGB): those show
    // the colours of the legend, `rampTexture` = Renderer::resultRamp().
    void drawSimulationLitTriangles(const Renderer::CameraXform& cam, uint64_t batchKey,
                                    const std::vector<float>& xyz, const std::vector<float>& nrm,
                                    const std::vector<float>* rgb, const std::vector<float>* scale,
                                    const float rgba[4], unsigned int rampTexture,
                                    uint64_t sourceRevision);
    // Lines that carry result values, in exactly the legend's colours.
    void drawSimulationResultSegments(const Renderer::CameraXform& cam, uint64_t batchKey,
                                      const std::vector<float>& xyz, const std::vector<float>& scale,
                                      float lineWidth, unsigned int rampTexture, uint64_t sourceRevision);
    // Removes batches not submitted since beginSimulationFrame. clearSimulationBuffers is also
    // used when the simulation overlay is hidden or the active workspace/document changes.
    void endSimulationFrame();
    void clearSimulationBuffers();

    // Restrict the following draws to a screen sub-rectangle of the target image, given as
    // fractions of the image (u right, v DOWN; 0..1). Used to keep scene-scale setup overlays
    // (flow tunnel planes/arrows) inside the viewport's clear region so they never streak behind
    // the glass panes. Renderer::beginOverlay establishes disabled scissoring; endScreenClip()
    // restores that baseline. No nesting.
    void beginScreenClip(const Renderer::CameraXform& cam, float u0, float v0, float u1, float v1);
    void endScreenClip();

private:
    void destroy();
    void clearDoc();
    void ensureCommonProgram();
    // Bind prog_ + upload the per-frame camera/clip uniforms shared by every draw path.
    void bindCommon(const Renderer::CameraXform& cam);

    struct FaceBuf { size_t body = 0, firstIndex = 0; int idxCount = 0; };
    struct EdgeBuf { int firstVertex = 0, vertCount = 0; };
    struct BodyBuf {
        unsigned int vao = 0;
        std::vector<int> faceCounts;
        std::vector<const void*> faceOffsets;
    };
    unsigned int lineVao_ = 0;       // edge lines of every body
    BatchBuffer bodyVbo_, bodyEbo_;  // geometry of every body; empty while an IdPass shares its own
    void appendFaceRange(const FaceBuf& face);
    void drawFaceRanges(const BodyBuf& body, const std::vector<int>& counts,
                        const std::vector<const void*>& offsets);
    void flushFaceRanges(size_t body);

    struct SourceStamp {
        const float* data = nullptr;
        size_t size = 0;
        uint64_t sample = 0;
        std::vector<float> snapshot;
    };
    static bool updateSourceStamp(SourceStamp& stamp, const std::vector<float>& values);
    struct GeometryBuf {
        unsigned int vao = 0, vbo = 0, primitive = 0;
        const std::vector<float>* source = nullptr;
        SourceStamp content;
        uint64_t generation = 0, lastUse = 0;
    };
    GeometryBuf& prepareGeometryBuffer(const std::vector<float>& xyz, unsigned int primitive);
    void clearGeometryBuffers();

    struct SimulationBuf {
        unsigned int vao = 0, vbo = 0, primitive = 0;
        unsigned int nrmVbo = 0, rgbVbo = 0, scaleVbo = 0;
        bool lit = false, hasColor = false, hasScale = false;
        int vertCount = 0;
        uint64_t sourceRevision = 0;
        uint64_t lastFrame = 0;
        SourceStamp positions, normals, colors, scale;
    };
    void drawSimulationLit(const Renderer::CameraXform& cam, uint64_t batchKey, unsigned int primitive,
                           const std::vector<float>& xyz, const std::vector<float>* nrm,
                           const std::vector<float>* rgb, const std::vector<float>* scale,
                           const float rgba[4], unsigned int rampTexture, uint64_t sourceRevision);
    SimulationBuf* prepareSimulationBuffer(uint64_t batchKey, unsigned int primitive,
                                           const std::vector<float>& xyz,
                                           uint64_t sourceRevision);
    // lookups keyed by (body_id<<32)|topo_id — the same packing callers use for face keys.
    static uint64_t key(uint32_t body, uint32_t topo) { return ((uint64_t)body << 32) | topo; }
    const FaceBuf* findFace(uint32_t body, uint32_t face_id) const;
    const EdgeBuf* findEdge(uint32_t body, uint32_t edge_id) const;
    bool findVert(uint32_t body, uint32_t vert_id, float out[3]) const;

    void drawHit(const Renderer::CameraXform& cam, const PickHit& h, const float rgba[4]);

    unsigned int prog_ = 0;     // flat color (faces wash + edges)
    unsigned int litProg_ = 0;
    int uLitMVP_ = -1, uLitColor_ = -1, uLitHasColor_ = -1, uLitViewDir_ = -1;
    int uLitHasScale_ = -1, uLitShaded_ = -1, uLitRamp_ = -1;
    int uLitClipCount_ = -1, uLitClipN_ = -1, uLitClipOff_ = -1;
    unsigned int vao_ = 0, vbo_ = 0;  // scratch buffer for single-vertex point draws
    unsigned int segVao_ = 0, segVbo_ = 0;  // dynamic buffer for line batches
    std::array<GeometryBuf, 16> geometryBufs_;
    uint64_t geometryUse_ = 0, camGeneration_ = 0;
    bool camFrameActive_ = false;
    unsigned int camMarkerVao_ = 0, camMarkerVbo_ = 0;  // fixed CAM tool/spindle geometry
    // Uniform locations, cached once after link (queried by string per draw call before).
    int uMVP_ = -1, uColor_ = -1, uOffset_ = -1;
    int uClipCount_ = -1, uClipN_ = -1, uClipOff_ = -1;

    uint64_t docGeneration_ = 0;
    std::unordered_map<uint64_t, FaceBuf> faces_;
    std::unordered_map<uint64_t, EdgeBuf> edges_;
    std::unordered_map<uint64_t, std::array<float, 3>> verts_;
    std::vector<BodyBuf> bodies_;
    std::unordered_map<uint32_t, size_t> bodyIndices_;
    std::vector<int> faceBatchCounts_;
    std::vector<const void*> faceBatchOffsets_;
    std::unordered_map<uint64_t, SimulationBuf> simulationBufs_;
    uint64_t simulationGeneration_ = 0;
    uint64_t simulationDocumentScope_ = 0;
    uint64_t simulationFrame_ = 0;
    bool behindModel_ = false;
    bool simulationFrameActive_ = false;

    float hoverCol_[4] = {0.176f, 0.831f, 0.749f, 0.45f};      // teal wash (hover, not selected)
    // Amber's bright RGB channels (esp. R=1.0) composite lighter than teal against gray shaded
    // geometry even at higher alpha, so a plain alpha bump alone doesn't read as "more prominent
    // than hover" — the RGB is darkened/desaturated too so SELECTED unambiguously outweighs HOVER.
    float selCol_[4] = {0.850f, 0.480f, 0.100f, 0.70f};        // amber wash (selected), darkened + more opaque
    float selHoverCol_[4] = {0.550f, 0.341f, 0.099f, 0.75f};   // darker amber (selected AND hovered)
    // C37-C: feature-highlight color — slightly dimmer amber (same hue, lower alpha)
    float featHlCol_[4] = {1.000f, 0.620f, 0.180f, 0.30f};
    // Line/point width multiplier — see setWidthScale. Default = Renderer supersample factor (3x).
    float widthScale_ = 3.0f;
    int clipCount_ = 0;
    float clipNormals_[3][3] = {{1,0,0},{0,1,0},{0,0,1}};
    float clipOffsets_[3] = {0,0,0};
    bool screenClipActive_ = false;
};

}  // namespace render
