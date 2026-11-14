/**
 * @file spatiandstereo.h
 * @brief Whether spatiand is watching, and whether it wants two eyes.
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * SpatiWorld Viewer Source Code
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 * $/LicenseInfo$
 */

#ifndef SPATIANDSTEREO_H
#define SPATIANDSTEREO_H

#include "stdtypes.h"
#include "llrect.h"
#include "llhandle.h"
#include "llcoord.h"

#include <cstddef>

class LLQuaternion;
class LLVector3;
class LLRenderTarget;
class LLFloater;

// Run as a remote application of a spatiand host, this viewer may be asked to draw both of the
// wearer's eyes into one window. Being remote and being in a headset are asked separately on
// purpose: the same protocol is meant to carry an ordinary window to an ordinary flat desktop,
// and a viewer that read "spatiand is there" as "draw two eyes" would be wrong the day that
// happens.
class SpatiandStereo
{
public:
    enum EEyes
    {
        EYES_MONO,
        EYES_SIDE_BY_SIDE,
        EYES_TOP_BOTTOM,
    };

    // Read what spatiand-host launched us with. Called once the world is up, never before: the
    // login window stays an ordinary flat window whatever ends up watching it.
    static void detect();

    static bool isRemote() { return sRemote; }
    static EEyes eyes() { return sEyes; }
    // Only side-by-side is drawn so far. Top/bottom is a value the protocol has and this
    // viewer does not yet honour, so it stays one eye rather than drawing the wrong thing.
    static bool isStereo() { return sEyes == EYES_SIDE_BY_SIDE; }
    // While one of these lives, a frame is drawn as a window's: one view, where the world view
    // has been put, which is then left alone. For a picture taken between the room's frames;
    // nothing is resized or told to the host.
    struct OneView
    {
        OneView() : mEyes(sEyes) { sEyes = EYES_MONO; sOneView = true; }
        ~OneView() { sEyes = mEyes; sOneView = false; }
        EEyes mEyes;
    };
    static bool oneView() { return sOneView; }

    // **The canvas: more room than the view.** In stereo the viewer lays itself out on a
    // canvas larger than one eye -- SpatiWorldCanvasWidth by SpatiWorldCanvasHeight views --
    // and the world is drawn in the view-sized box in its middle. Menus, the menu bar, the
    // toolbars and dialogs are kept in the box, where they cannot be lost; floaters and HUD
    // attachments may be put anywhere on the canvas, around the view, to be looked at by
    // turning the head. The whole canvas is the UI panel set in front of the aim.
    //
    // Given the size of one eye, the size to lay out in. Remembers the eye.
    static void canvasFor(S32 eye_width, S32 eye_height, S32& width, S32& height);
    // The box the world is drawn in, in raw canvas pixels.
    static LLRect boxRaw(const LLRect& canvas_raw);
    // Keep the box's chrome in the box and let the floaters out of it. After every reshape.
    static void arrangeCanvas();
    // HUD attachments are laid out for the box; drawn on the whole canvas they keep their
    // size and place, and may be moved out past its edges.
    static void fitHudToCanvas();
    // That box in the main view's UI coordinates, for finding what HUD prim the pointer is on
    // (LLViewerWindow::mousePointHUD). False when not in stereo.
    static bool hudBox(LLRect& box);
    // **A selected HUD prim's outline and edit handles are drawn on it.** Firestorm draws them
    // with a projection of their own, made for a HUD that fills the view; called right after
    // that projection is reset, this puts the HUD's fit in front of it. Only while the UI panel
    // is drawn, which in stereo is where a HUD's selection is drawn, with the HUD.
    static void fitHudProjection();
    // Whether one of the UI panel's layers is being drawn.
    static bool drawingPanel();
    // **Edit handles are grabbed where they are drawn.** The edit tools take the pointer as if
    // the view began at the window's corner, as in 2D it does; in stereo the view is the box in
    // the middle of the canvas. Moves x and y (main view UI coordinates) into the box's own.
    // False, and nothing moved, outside stereo.
    static bool toViewBox(S32& x, S32& y);
    // The visibility frame the HUD was last drawn in, for picking it (see
    // LLSpatialPartition::sPickVisibleFrame); 0 when it was not drawn. Always 0 outside stereo.
    static U32 hudVisibleFrame();
    // **The HUD covers the layer it is drawn in.** The UI layer is laid over the world by its
    // alpha, and the HUD's passes keep alpha writes off (and an alpha object's blend only ever
    // lowers alpha), so a HUD drawn there left no coverage and vanished. Wherever the HUD's
    // solid and cut-out faces wrote depth, the layer is covered; called before the HUD's alpha
    // pass, whose objects then add their own alpha (see LLRender::sLayerAlpha), so a clear prim
    // over a button does not turn into a black box. Once per HUD drawing; cheap to call again.
    static void coverHud();
    // For seeing what each UI layer holds: the next frame's layers are saved as PNG files in
    // dir, floaters.png, active.png and chrome.png. dumpingLayers is true until they are.
    static void dumpLayers(const std::string& dir);
    static bool dumpingLayers() { return !sDumpDir.empty(); }
    // **A floater's title bar stays where it can be grabbed.** The menu bar, navigation bar and
    // toolbars stand in front of the floaters, so a floater dragged up under the menu bar had
    // its title bar covered by it: every click there went to the menus, and the window could
    // not be taken hold of again. Once a frame, any floater not being dragged whose title bar
    // is under one of them is moved the shortest way clear, and keeps that place.
    static void keepHeadersReachable();
    // The box the chrome and the menus are kept in, in the main view's UI coordinates: the
    // view, less the edges one eye or the other cannot see. False when not in stereo.
    static bool chromeBox(LLRect& box);

    static S32 eyeCount() { return isStereo() ? 2 : 1; }
    // Which eye is being drawn: 0 left, 1 right, NO_EYE between passes. Between passes the
    // camera is the middle of the head, so whatever projects through it outside drawing (a
    // pick, a name tag's placement) is not off to one side.
    enum { NO_EYE = -1 };
    static S32 currentEye() { return sCurrentEye; }
    static void setEye(S32 eye) { sCurrentEye = eye; }

    // **Each eye in a framebuffer of its own.** An eye is drawn into an offscreen target the
    // size of one eye, at 0,0, and only then copied into its half of the window. Drawing it
    // straight into its half with an offset viewport leaked at every seam: the UI's scissor is
    // in window coordinates, whole-window clears wiped the other eye, a resize re-fed the
    // halved width. To the viewer each pass is an ordinary single-window frame, and nothing in
    // it has to know there are two.
    static void beginEye();
    static void endEye();
    // Show the frame: one swap, after both eyes are in the window.
    static void present();

    // Read what spatiand-host has said, and act on it. It says one thing: the size the session
    // wants the two eyes drawn at, which is the glasses' own and not whatever this window
    // happened to be. Called once a frame, before and after login alike; one non-blocking read.
    static void listen();

    // **The room with glasses on, an ordinary window without.** One function for start-up and
    // for `set_glasses`, so the two cannot disagree. A viewer that was not launched as a
    // side-by-side one has nothing to switch to and ignores it.
    static void setRoom(bool room);

    // How far this eye sits from the middle of the head, in metres: negative is left of it.
    static F32 currentEyeShift();
    static F32 eyeSeparation() { return sEyeSeparation; }

    // **Where the head is turned, relative to where the avatar is aiming.** In the camera's own
    // frame: +X along the aim, +Y to its left, +Z up. The view is the aim turned by this; the
    // aim itself -- what the thumbsticks steer and the avatar follows -- is left alone, so the
    // wearer can look around without changing where they are going.
    //
    // Read from the shared-memory ring spatiand-host hands this process, newest sample, taken
    // the moment it is asked for. False when there is no head to follow: no ring, nothing in it
    // yet, or nothing recent (the headset asleep, the session gone). Then the view is the aim,
    // which is what an ordinary flat viewer does.
    static bool headRotation(LLQuaternion& rotation);

    // Turn an aim -- its three axes -- by the wearer's head, in place, so they become the view.
    // Left exactly as they were when there is no head to follow.
    static void turnByHead(LLVector3& at, LLVector3& left, LLVector3& up);

    // **The camera is the aim, except while an eye is being drawn.** Between frames
    // LLViewerCamera points where the avatar aims, or where the flycam does: the sticks steer
    // it, picks and hovers are cast through it, the UI is laid out in front of it. Only for
    // the passes that draw the eyes is it turned by the head, and then put back. So the head
    // changes what is seen and nothing else, and a click lands where it was laid out, which
    // mapCursor makes the same place it was seen.
    static void beginFrame();
    static void endFrame();

    // Map the pointer between the view that is shown and the aim the UI is laid out in:
    // LLWindow::sCursorMap while drawing two eyes. Window coordinates, one eye wide.
    static bool mapCursor(S32& x, S32& y, bool to_layout);
    // Where the middle of what the wearer sees is in the layout, scaled UI coordinates from
    // the bottom: where a warp to "the centre" belongs. See LLViewerWindow::moveCursorToCenter.
    static bool viewCentre(S32& x, S32& y);

    // **The canvas is a cylinder.** Around the wearer, at each layer's distance, with the box
    // in the middle of it facing the aim: across, a canvas pixel is an angle, so a window moved
    // out to the side stays as near and as big as it was in front instead of receding along a
    // flat plane; up and down it is straight. Every conversion between a place on the canvas
    // and a direction goes through these two, so the panel, the cursor, the pointer and a pick
    // into the world all agree. Raw canvas pixels, y from the bottom; the direction is in the
    // aim's frame -- along it, to its right, up -- with the level part of unit length, so a
    // point on a layer is simply the direction times the layer's distance.
    static bool canvasToAim(F32 x, F32 y, F32& forward, F32& right, F32& up);
    static bool aimToCanvas(F32 forward, F32 right, F32 up, F32& x, F32& y);
    // A pick's direction for a place in the layout, in the agent's frame: what
    // LLViewerWindow::mouseDirectionGlobal gives in stereo. Scaled UI coordinates.
    static bool layoutDirection(S32 x, S32 y, LLVector3& direction);

    // **The UI is a panel in front of the aim.** Menus, floaters and HUD attachments are drawn
    // once a frame into a target of their own, laid out exactly as on a flat screen, and that
    // target is set in the world in front of the aim, filling the view the aim has. Each eye
    // then sees it where it stands, with the head free to look away from it and back -- so a
    // button in a corner is reached by turning the head a little, not by straining the eyes.
    // beginUI is true once a frame, in the first eye, with the panel's target bound; drawUI
    // puts the panel into whichever eye is being drawn.
    //
    // Three layers, at three depths. The floaters (and HUD attachments) are the far one; the
    // floater being worked in -- the one with focus -- steps out of them towards the wearer,
    // SpatiWorldActiveDistance away; the menu bar, toolbars, chat bar, menus and tooltips are
    // the nearest, SpatiWorldChromeDistance away -- the controls a hand reaches for stand in
    // front of the windows they control, and a menu is never behind the floater it opened
    // over. Each is drawn once a frame, in the first eye.
    enum ELayer { LAYER_FLOATERS, LAYER_ACTIVE, LAYER_CHROME };
    static bool beginUI(ELayer layer);
    static void endUI(ELayer layer);
    // A floater layer's contents: the floater view's branch of the UI, all of it but the
    // active floater for LAYER_FLOATERS, and only that floater for LAYER_ACTIVE.
    static void drawFloaters(ELayer layer);
    static void drawUI();
    // **The pointer, drawn here and at its depth.** spatiand knows which way the pointer points
    // and nothing about how far away the thing under it is; this viewer knows both. So it asks
    // spatiand not to draw its reticle over the room (set_cursor_drawn) and draws its own, per
    // eye: on the panel when the pointer is over the UI, on whatever the pointer rests on in the
    // world otherwise, and far off over the sky.
    static void drawCursor();
    // The eye's own matrices, as the world was drawn with them this pass, to draw the panel
    // with. Taken where the UI starts drawing: later perspective setups in the pass (probes,
    // impostors) use other fields of view, and a panel drawn through one of those stands at
    // the wrong depth.
    static void noteEyeMatrices(const F32* projection, const F32* modelview);

    // The joystick button that detaches the camera from the avatar, and gives it back.
    //
    // Second Life hard-wires this to button 0, which on a 3D mouse is the left button and on a
    // gamepad is A -- the button a thumb rests on to jump or confirm. Under spatiand the
    // default is the right stick's click instead: the right stick is already the camera, so
    // pressing it to set the camera free is where a hand expects it to be. SpatiWorldFlycamButton
    // overrides either; -1 means "whichever of those fits".
    static S32 flycamButton();

    // The glasses' field of view, as the camera wants it: the vertical angle in radians and
    // the width-to-height ratio. What the viewer draws has to be exactly what the glasses show,
    // or a turn of the head moves the world by the wrong amount and it swims. False when not
    // drawing two eyes, or before the first pose has arrived.
    static bool eyeView(F32& vertical, F32& aspect);

private:
    static bool  sRemote;
    static EEyes sEyes;
    static bool  sOneView;
    static S32   sCurrentEye;
    static F32   sEyeSeparation;

    static void mapPoses();
    static LLRenderTarget* sEyeTarget;
    static LLRenderTarget* sUITarget;
    static LLRenderTarget* sFloaterTarget;
    static LLRenderTarget* sActiveTarget;
    static bool sFloatersDrawn;
    static bool sActiveDrawn;
    static bool sPointerOnFloaters;
    // The floater with focus, top-level, found once a frame when the floaters are drawn.
    static LLHandle<LLFloater> sActive;
    static LLFloater* findActiveFloater();
    // The top-level floater whose rectangle is under the pointer, frontmost first.
    static LLFloater* floaterAt(const LLCoordGL& mouse);
    static void drawLayer(LLRenderTarget* target, F32 distance);
    static S32 sEyeWidth;
    static S32 sEyeHeight;
    // The box on the canvas, as it was when this frame began; while the eyes are drawn the
    // world view is moved to the origin, and this is where it really is.
    static LLRect sBoxRaw;
    static LLRect sChromeBox;
    static bool sHudCovered;
    static U32 sHudFrame;
    static std::string sDumpDir;
    // Whether the UI covers the pixel under the pointer, read back when the panel is drawn.
    static bool sPointerOnUI;
    static bool sUIDrawn;
    // The aim and the view this frame was drawn with, and its field of view.
    static bool sFrameKnown;
    static bool sTurned;
    static LLVector3 sAimAt, sAimLeft, sAimUp;
    static LLVector3 sViewAt, sViewLeft, sViewUp;
    static F32 sFrameView;
    static F32 sFrameAspect;
    static F32 sEyeProjection[16];
    static F32 sEyeModelview[16];
    static bool sEyeMatricesKnown;
    // What spatiand-host last said the picture should be, both eyes together, and what this
    // viewer last asked its window to become.
    static U32 sRenderWidth;
    static U32 sRenderHeight;
    static U32 sAskedWidth;
    static U32 sAskedHeight;
    static void askForSize();
    // The room or an ordinary window. See setRoom.
    static bool sWantsRoom;   // launched as a side-by-side viewer, so it can be the room
    static bool sGlassesSaid; // the host has said, before detect ran
    static bool sDetected;
    static bool sGlasses;     // the session has glasses on (assumed until told otherwise)
    static void becomeRoom(bool at_start);
    static void becomeWindow();
    static void restoreWindowLayout();
    // Say something to spatiand-host down the control socket, in spatiand_xr_v1's words.
    static void tell(const char* message);
    static const U8* sPoses;
    static size_t    sPosesSize;
};

#endif // SPATIANDSTEREO_H
