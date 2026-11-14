/**
 * @file spatiandstereo.cpp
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

#include "llviewerprecompiledheaders.h"

#include "spatiandstereo.h"

#include "llviewerwindow.h"
#include "llwindow.h"
#include "llquaternion.h"
#include "llviewercontrol.h"
#include "llviewerjoystick.h"
#include "llviewercamera.h"
#include "llrendertarget.h"
#include "llgl.h"
#include "llrender.h"
#include "llglslshader.h"
#include "llfloater.h"
#include "lltoolpie.h"
#include "llagent.h"
#include "llviewertexture.h"
#include "llframetimer.h"
#include "llview.h"
#include "llrootview.h"
#include "llmenugl.h"
#include "llfocusmgr.h"
#include "lltoolbarview.h"
#include "llviewermenu.h"
#include "llimagepng.h"
#include "lldrawable.h"
#include "v3math.h"

#include <cmath>
#include <cstdio>
#include <sys/socket.h>
#include "v3math.h"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/mman.h>

bool                  SpatiandStereo::sRemote = false;
SpatiandStereo::EEyes SpatiandStereo::sEyes = SpatiandStereo::EYES_MONO;
bool SpatiandStereo::sOneView = false;
S32                   SpatiandStereo::sCurrentEye = SpatiandStereo::NO_EYE;
F32                   SpatiandStereo::sEyeSeparation = 0.064f;
const U8*             SpatiandStereo::sPoses = NULL;
LLRenderTarget*       SpatiandStereo::sEyeTarget = NULL;
LLRenderTarget*       SpatiandStereo::sUITarget = NULL;
LLRenderTarget*       SpatiandStereo::sFloaterTarget = NULL;
LLRenderTarget*       SpatiandStereo::sActiveTarget = NULL;
bool                  SpatiandStereo::sFloatersDrawn = false;
bool                  SpatiandStereo::sActiveDrawn = false;
LLHandle<LLFloater>   SpatiandStereo::sActive;
bool                  SpatiandStereo::sPointerOnFloaters = false;
S32                   SpatiandStereo::sEyeWidth = 0;
S32                   SpatiandStereo::sEyeHeight = 0;
LLRect                SpatiandStereo::sBoxRaw;
bool                  SpatiandStereo::sHudCovered = false;
U32                   SpatiandStereo::sHudFrame = 0;
std::string           SpatiandStereo::sDumpDir;
LLRect                SpatiandStereo::sChromeBox;
bool                  SpatiandStereo::sPointerOnUI = false;
bool                  SpatiandStereo::sUIDrawn = false;
bool                  SpatiandStereo::sFrameKnown = false;
bool                  SpatiandStereo::sTurned = false;
LLVector3             SpatiandStereo::sAimAt;
LLVector3             SpatiandStereo::sAimLeft;
LLVector3             SpatiandStereo::sAimUp;
LLVector3             SpatiandStereo::sViewAt;
LLVector3             SpatiandStereo::sViewLeft;
LLVector3             SpatiandStereo::sViewUp;
F32                   SpatiandStereo::sFrameView = 0.f;
F32                   SpatiandStereo::sFrameAspect = 0.f;
F32                   SpatiandStereo::sEyeProjection[16];
F32                   SpatiandStereo::sEyeModelview[16];
bool                  SpatiandStereo::sEyeMatricesKnown = false;
U32                   SpatiandStereo::sRenderWidth = 0;
U32                   SpatiandStereo::sRenderHeight = 0;
U32                   SpatiandStereo::sAskedWidth = 0;
U32                   SpatiandStereo::sAskedHeight = 0;
bool                  SpatiandStereo::sWantsRoom = false;
bool                  SpatiandStereo::sGlasses = true;
bool                  SpatiandStereo::sGlassesSaid = false;
bool                  SpatiandStereo::sDetected = false;
size_t                SpatiandStereo::sPosesSize = 0;

namespace
{
    // The pose ring, exactly as spatiand_xr_v1.xml lays it out and spatiand_proto::pose checks
    // it: little-endian, naturally aligned, OpenXR's frame (+X right, +Y up, -Z forward) and
    // OpenXR's field order. The asserts are the same numbers that test pins on the other side,
    // so a layout change breaks the build here rather than turning the head sideways.
    struct PoseHeader
    {
        U32 version;
        U32 slot_count;
        U32 slot_stride;
        U32 slots_offset;
        U64 write_index;
        U64 reserved;
    };

    struct PoseEye
    {
        F32 orientation[4]; // x, y, z, w
        F32 position[3];
        F32 pad;
        F32 fov[4];         // angleLeft, angleRight, angleUp, angleDown
    };

    struct PoseSlot
    {
        U64 seq;
        S64 sample_ns;
        S64 predicted_ns;
        S64 reserved;
        F32 head_orientation[4];
        F32 head_position[3];
        F32 pad;
        PoseEye eye[2];
    };

    static_assert(sizeof(PoseHeader) == 32, "pose ring header layout");
    static_assert(sizeof(PoseEye) == 48, "pose ring eye layout");
    static_assert(sizeof(PoseSlot) == 160, "pose ring slot layout");

    // A pose older than this is the headset asleep or the session gone, not a head holding
    // still -- a still head is still written every frame. Past it the view goes back to the aim
    // rather than staying turned towards wherever the wearer last looked.
    const S64 STALE_NS = 500 * 1000 * 1000;

    S64 monotonic_ns()
    {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (S64)ts.tv_sec * 1000000000LL + ts.tv_nsec;
    }

    // The reader's half of the seqlock: newest slot, stepping back one if the writer is in it.
    bool read_newest(const U8* memory, PoseSlot& out)
    {
        const volatile PoseHeader* header = (const volatile PoseHeader*)memory;
        U64 written = header->write_index;
        if (written == 0)
        {
            return false;
        }
        const U32 mask = header->slot_count - 1;
        const U8* slots = memory + header->slots_offset;
        const U32 stride = header->slot_stride;
        for (U64 back = 1; back <= 2 && back <= written; ++back)
        {
            const volatile PoseSlot* at =
                (const volatile PoseSlot*)(slots + (size_t)((written - back) & mask) * stride);
            U64 before = at->seq;
            std::atomic_thread_fence(std::memory_order_acquire);
            memcpy(&out, (const void*)at, sizeof(PoseSlot));
            std::atomic_thread_fence(std::memory_order_acquire);
            U64 after = at->seq;
            if ((before & 1) == 0 && before == after)
            {
                return true;
            }
        }
        return false;
    }
}

namespace
{
    // An unset variable and an empty one mean the same thing here: nobody said.
    const char* said(const char* name)
    {
        const char* value = getenv(name);
        return (value && value[0]) ? value : NULL;
    }
}

void SpatiandStereo::detect()
{
    sRemote = (said("SPATIAND_REMOTE_APP") != NULL);

    sEyes = EYES_MONO;
    if (sRemote)
    {
        const char* eyes = said("SPATIAND_EYES");
        if (eyes)
        {
            if (!strcmp(eyes, "side_by_side"))
            {
                sEyes = EYES_SIDE_BY_SIDE;
            }
            else if (!strcmp(eyes, "top_bottom"))
            {
                sEyes = EYES_TOP_BOTTOM;
            }
        }
    }

    // **The glasses' answer is stronger than SPATIAND_EYES.** A session without glasses (a Mac
    // window) says so at launch; the viewer then starts flat, with no flash of the room, and
    // can still become the room when `set_glasses 1` arrives.
    sWantsRoom = (sEyes == EYES_SIDE_BY_SIDE);
    // Unless the host has already said, on the control socket: this runs at login, ten seconds
    // or so after launch, and a session that learnt it had no glasses in the meantime (a Mac
    // that connects after the launch) must not have that forgotten.
    sDetected = true;
    if (!sGlassesSaid)
    {
        sGlasses = true;
        if (const char* glasses = said("SPATIAND_GLASSES"))
        {
            sGlasses = strcmp(glasses, "0") != 0;
        }
    }
    if (sWantsRoom && !sGlasses)
    {
        sEyes = EYES_MONO;
    }

    // The wearer's own separation, once the host knows how to measure it. Until then every
    // head is the population average, which is wrong for everybody by a millimetre or two and
    // is still better than guessing per viewer.
    if (const char* sep = said("SPATIAND_EYE_SEPARATION"))
    {
        F32 metres = (F32)atof(sep);
        if (metres > 0.f && metres < 0.2f)
        {
            sEyeSeparation = metres;
        }
        else
        {
            LL_WARNS("Spatiand") << "ignoring SPATIAND_EYE_SEPARATION=" << sep
                                 << ", which is not a plausible distance between two eyes" << LL_ENDL;
        }
    }

    sCurrentEye = NO_EYE;

    if (sRemote)
    {
        mapPoses();
    }

    if (!sRemote)
    {
        LL_INFOS("Spatiand") << "not a spatiand remote application; drawing one eye" << LL_ENDL;
        return;
    }

    LL_INFOS("Spatiand") << "spatiand remote application '" << getenv("SPATIAND_REMOTE_APP")
                         << "', eyes=" << (sEyes == EYES_SIDE_BY_SIDE ? "side_by_side"
                                        : sEyes == EYES_TOP_BOTTOM   ? "top_bottom" : "mono")
                         << LL_ENDL;

    if (sEyes == EYES_TOP_BOTTOM)
    {
        LL_WARNS("Spatiand") << "top/bottom packing is not drawn yet; staying on one eye" << LL_ENDL;
        return;
    }

    if (sWantsRoom && !sGlasses)
    {
        LL_INFOS("Spatiand") << "the session has no glasses on; starting as a window" << LL_ENDL;
        becomeWindow();
        return;
    }

    becomeRoom(true);
}

void SpatiandStereo::setRoom(bool room)
{
    if (!sDetected)
    {
        // Before login: nothing to switch yet, but it is not lost -- see detect.
        sGlasses = room;
        sGlassesSaid = true;
        return;
    }
    if (!sRemote || !sWantsRoom || room == sGlasses)
    {
        return;
    }
    sGlasses = room;
    LL_INFOS("Spatiand") << (room ? "glasses are on: becoming the room" : "no glasses: becoming a window")
                         << LL_ENDL;
    if (room)
    {
        becomeRoom(false);
    }
    else
    {
        becomeWindow();
    }
}

void SpatiandStereo::becomeRoom(bool at_start)
{
    sEyes = EYES_SIDE_BY_SIDE;
    if (!gViewerWindow || !gViewerWindow->getWindow())
    {
        return;
    }

    // **Twice as wide, not half the eye.** The window keeps the width it has been laid out for
    // and gains a second copy of it beside itself, so each eye is drawn at the resolution the
    // one flat window had rather than at half of it. Everything inside the viewer goes on
    // believing the window is one eye wide — see LLViewerWindow::reshape, which halves what
    // the compositor hands back.
    // The size spatiand said, if it has; otherwise twice the window as it is, which is at least
    // two eyes of the size this viewer was already drawing.
    // (Not when switching: this is called from listen, which is already reading.)
    if (at_start)
    {
        listen();
    }
    // Asked afresh: the window was one eye wide and has to become two.
    sAskedWidth = 0;
    sAskedHeight = 0;
    askForSize();
    // Menu rows a pointer can land on from a metre away. Read before the layout below, which
    // is also what brings in the stereo UI scale (LLViewerWindow::calcDisplayScale).
    LLMenuGL::sItemPadding = llclamp(gSavedSettings.getS32("SpatiWorldMenuPadding"), 4, 32);

    // And lay out for two eyes now, whether or not the window changes size: a window that is
    // already the size asked for -- the last session's, remembered -- sends no resize, and
    // without one the viewer would go on believing the whole double-width window is one eye.
    {
        LLCoordWindow size;
        if (gViewerWindow->getWindow()->getSize(&size))
        {
            gViewerWindow->handleResize(gViewerWindow->getWindow(), size.mX, size.mY);
        }
    }

    // The glasses' own field of view, told to the simulator once. It decides what the region
    // sends, and a viewer that claims SL's sixty degrees while showing the glasses' thirty
    // gets sent twice the world it can see. Per frame the camera is held to it quietly; see
    // LLViewerCamera::updateCameraLocation.
    F32 vertical = 0.f, aspect = 0.f;
    if (eyeView(vertical, aspect))
    {
        LLViewerCamera::getInstance()->setDefaultFOV(vertical);
        LL_INFOS("Spatiand") << "drawing at the glasses' field of view: "
                             << (vertical * RAD_TO_DEG) << " degrees high, aspect " << aspect << LL_ENDL;
    }

    // The pointer arrives where the wearer sees it; the UI is laid out where the avatar aims.
    LLWindow::sCursorMap = &SpatiandStereo::mapCursor;

    // And say what this window has become: two eyes, side by side, and the room itself rather
    // than a window in it. spatiand-host passes it on; the session claims it on its side.
    tell("set_eye_layout side_by_side");
    tell("set_layer projection");
    tell("set_cursor_drawn 1");
}

// Put back what arrangeCanvas moved, as main_view.xml has it: the menus and the world's panel
// fill the window, the navigation bar hangs under the menu bar, the progress bar sits at the
// bottom, and the floaters live in the world's panel again.
void SpatiandStereo::restoreWindowLayout()
{
    LLView* main_view = gViewerWindow ? gViewerWindow->getMainView() : NULL;
    if (!main_view)
    {
        return;
    }
    const LLRect canvas = main_view->getLocalRect();
    if (LLView* stack = main_view->findChildView("menu_stack", false))
    {
        stack->setFollowsAll();
        stack->setShape(canvas);
    }
    if (LLView* nav = main_view->findChildView("navigation_bar", false))
    {
        LLRect rect = nav->getRect();
        rect.setLeftTopAndSize(0, canvas.getHeight() - 19, canvas.getWidth(), rect.getHeight());
        nav->setFollows(FOLLOWS_LEFT | FOLLOWS_TOP | FOLLOWS_RIGHT);
        nav->setShape(rect);
    }
    if (LLView* mini = main_view->findChildView("progress_view_mini", false))
    {
        LLRect rect = mini->getRect();
        rect.setLeftTopAndSize((canvas.getWidth() - rect.getWidth()) / 2, 78, rect.getWidth(),
                               rect.getHeight());
        mini->setFollows(FOLLOWS_BOTTOM | FOLLOWS_LEFT | FOLLOWS_RIGHT);
        mini->setShape(rect);
    }
    if (gFloaterView && gFloaterView->getParent() == main_view)
    {
        if (LLView* world = main_view->findChildView("world_panel", true))
        {
            main_view->removeChild(gFloaterView);
            world->addChild(gFloaterView);
            gFloaterView->setFollowsAll();
            gFloaterView->setShape(world->getLocalRect());
            // The toolbars stand in front of the floaters in the window, as the layout has it.
            if (LLView* toolbars = world->findChildView("toolbar_view_holder", false))
            {
                world->sendChildToFront(toolbars);
            }
        }
    }
}

void SpatiandStereo::becomeWindow()
{
    sEyes = EYES_MONO;
    sCurrentEye = NO_EYE;
    // The normal pointer, drawn by the viewer; the head no longer turns the camera and the UI is
    // the ordinary one (everything else here is guarded by isStereo()).
    LLWindow::sCursorMap = nullptr;
    LLWindow::sLayoutHeight = 0;
    sChromeBox = LLRect();
    tell("set_eye_layout mono");
    tell("set_layer window");
    tell("set_cursor_drawn 0");

    if (!gViewerWindow || !gViewerWindow->getWindow())
    {
        return;
    }
    // Back to the viewer's own field of view, the person's setting and not the glasses'.
    LLViewerCamera::getInstance()->setDefaultFOV(gSavedSettings.getF32("CameraAngle"));

    restoreWindowLayout();

    // One eye wide again. A window left at two eyes' width would be stretched, so ask for half
    // of it once, when it had been made the room's size; after that the window is whatever the
    // person makes it (the host resizes it). The size is laid out at once either way, so the
    // viewer does not go on believing the window is the size it had.
    LLCoordWindow size;
    if (sAskedWidth && gViewerWindow->getWindow()->getSize(&size))
    {
        size.mX = llmax(size.mX / 2, 320);
        gViewerWindow->getWindow()->setSize(size);
    }
    sAskedWidth = 0;
    sAskedHeight = 0;
    if (gViewerWindow->getWindow()->getSize(&size))
    {
        gViewerWindow->handleResize(gViewerWindow->getWindow(), size.mX, size.mY);
    }
}

void SpatiandStereo::tell(const char* message)
{
    const char* fd_text = getenv("SPATIAND_CONTROL_FD");
    if (!fd_text || !fd_text[0])
    {
        LL_WARNS("Spatiand") << "cannot say '" << message << "': spatiand-host gave no control socket"
                             << " (the catalogue entry is not kind = \"vr\")" << LL_ENDL;
        return;
    }
    int fd = atoi(fd_text);
    if (send(fd, message, strlen(message), MSG_NOSIGNAL) < 0)
    {
        LL_WARNS("Spatiand") << "could not say '" << message << "': " << strerror(errno) << LL_ENDL;
        return;
    }
    LL_INFOS("Spatiand") << "told spatiand-host: " << message << LL_ENDL;
}

F32 SpatiandStereo::currentEyeShift()
{
    if (!isStereo() || sCurrentEye == NO_EYE)
    {
        return 0.f;
    }
    return (sCurrentEye > 0) ? (sEyeSeparation * 0.5f) : (-sEyeSeparation * 0.5f);
}

void SpatiandStereo::mapPoses()
{
    const char* fd_text = getenv("SPATIAND_POSE_FD");
    const char* size_text = getenv("SPATIAND_POSE_SIZE");
    if (!fd_text || !fd_text[0] || !size_text || !size_text[0])
    {
        LL_INFOS("Spatiand") << "no head to follow: spatiand-host did not hand over a pose ring"
                             << " (the catalogue entry is not kind = \"vr\")" << LL_ENDL;
        return;
    }
    int fd = atoi(fd_text);
    size_t size = (size_t)strtoull(size_text, NULL, 10);
    if (fd < 0 || size < sizeof(PoseHeader))
    {
        LL_WARNS("Spatiand") << "ignoring a pose ring that cannot be right: fd " << fd_text
                             << ", " << size_text << " bytes" << LL_ENDL;
        return;
    }
    void* memory = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    if (memory == MAP_FAILED)
    {
        LL_WARNS("Spatiand") << "could not map the pose ring: " << strerror(errno) << LL_ENDL;
        return;
    }
    const PoseHeader* header = (const PoseHeader*)memory;
    const U32 count = header->slot_count;
    bool power_of_two = count && !(count & (count - 1));
    if (header->version != 1 || !power_of_two || header->slot_stride < sizeof(PoseSlot)
        || (size_t)header->slots_offset + (size_t)count * header->slot_stride > size)
    {
        LL_WARNS("Spatiand") << "the pose ring is not a layout this viewer knows (version "
                             << header->version << "); not following the head" << LL_ENDL;
        munmap(memory, size);
        return;
    }
    sPoses = (const U8*)memory;
    sPosesSize = size;
    LL_INFOS("Spatiand") << "following the head: pose ring mapped, " << count << " slots" << LL_ENDL;
}

bool SpatiandStereo::headRotation(LLQuaternion& rotation)
{
    if (!sPoses)
    {
        return false;
    }
    PoseSlot slot;
    if (!read_newest(sPoses, slot))
    {
        return false;
    }
    if (monotonic_ns() - slot.sample_ns > STALE_NS)
    {
        return false;
    }
    // OpenXR's frame to the camera's. OpenXR is +X right, +Y up, -Z forward; the camera here is
    // +X at, +Y left, +Z up -- the same frame spatiand itself thinks in. A vector (a, b, c) in
    // OpenXR's is (-c, -a, b) here, a pure rotation, so the quaternion's vector part maps the
    // same way and w is untouched. This is the inverse of spatiand's to_openxr, and getting it
    // backwards turns the world ninety degrees -- which looks like a tracking bug, not a sign.
    const F32* q = slot.head_orientation;
    rotation = LLQuaternion(-q[2], -q[0], q[1], q[3]);
    rotation.normalize();
    return true;
}

void SpatiandStereo::turnByHead(LLVector3& at, LLVector3& left, LLVector3& up)
{
    LLQuaternion head;
    if (!headRotation(head))
    {
        return;
    }
    // The head's own axes, expressed in the aim's frame, then carried out into the world by the
    // aim's axes: the view is the aim with the head's turn applied on top of it.
    const LLVector3 aim_at = at;
    const LLVector3 aim_left = left;
    const LLVector3 aim_up = up;
    const LLVector3 f = LLVector3::x_axis * head;
    const LLVector3 l = LLVector3::y_axis * head;
    const LLVector3 u = LLVector3::z_axis * head;
    at   = aim_at * f.mV[VX] + aim_left * f.mV[VY] + aim_up * f.mV[VZ];
    left = aim_at * l.mV[VX] + aim_left * l.mV[VY] + aim_up * l.mV[VZ];
    up   = aim_at * u.mV[VX] + aim_left * u.mV[VY] + aim_up * u.mV[VZ];
}

S32 SpatiandStereo::flycamButton()
{
    // Right stick click on spatiand's pad, counted the way libndofdev counts: every button in
    // code order, and the right stick's is the eleventh. See spatiand-pad's BUTTON_CODES.
    static const S32 RIGHT_STICK_CLICK = 10;
    static LLCachedControl<S32> chosen(gSavedSettings, "SpatiWorldFlycamButton", -1);
    S32 button = chosen();
    if (button < 0 || button >= MAX_JOYSTICK_BUTTONS)
    {
        button = sRemote ? RIGHT_STICK_CLICK : 0;
    }
    return button;
}

bool SpatiandStereo::eyeView(F32& vertical, F32& aspect)
{
    if (!isStereo() || !sPoses)
    {
        return false;
    }
    PoseSlot slot;
    if (!read_newest(sPoses, slot))
    {
        return false;
    }
    // XrFovf: angleLeft, angleRight, angleUp, angleDown -- signed, so left and down are negative.
    const F32* fov = slot.eye[0].fov;
    const F32 up = fov[2];
    const F32 down = fov[3];
    const F32 width = tanf(fov[1]) - tanf(fov[0]);
    const F32 height = tanf(up) - tanf(down);
    if (!(up > down) || !(width > 0.f) || !(height > 0.f))
    {
        return false;
    }
    vertical = up - down;
    aspect = width / height;
    return true;
}

void SpatiandStereo::beginEye()
{
    if (!isStereo() || !gViewerWindow)
    {
        return;
    }
    const U32 width = gViewerWindow->getWorldViewWidthRaw();
    const U32 height = gViewerWindow->getWorldViewHeightRaw();
    if (!sEyeTarget)
    {
        sEyeTarget = new LLRenderTarget();
    }
    if (sEyeTarget->getWidth() != width || sEyeTarget->getHeight() != height)
    {
        sEyeTarget->release();
        // With depth: the window it stands in for has one, and the viewer draws into it as if
        // it were that window.
        if (!sEyeTarget->allocate(width, height, GL_RGBA, true))
        {
            LL_WARNS("Spatiand") << "could not make a " << width << "x" << height
                                 << " target to draw an eye into" << LL_ENDL;
            return;
        }
        LL_INFOS("Spatiand") << "drawing each eye at " << width << "x" << height << LL_ENDL;
    }
    // As the bottom of the viewer's own stack of render targets, so that every target it binds
    // and flushes during the frame hands back to this one rather than to the window.
    sEyeTarget->bindTarget();
    sEyeTarget->clear();
}

void SpatiandStereo::endEye()
{
    if (!sEyeTarget || LLRenderTarget::getCurrentBoundTarget() != sEyeTarget)
    {
        return;
    }
    sEyeTarget->flush();
    // The eye was drawn at the origin; see beginFrame.
    const LLRect box = gViewerWindow->getWorldViewRectRaw();
    const S32 width = box.getWidth();
    const S32 height = box.getHeight();
    // Into its half of the window: the left eye at the left edge, the right one beside it.
    const S32 x = sCurrentEye > 0 ? width : 0;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, sEyeTarget->getFBO());
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glBlitFramebuffer(box.mLeft, box.mBottom, box.mRight, box.mTop, x, 0, x + width, height,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void SpatiandStereo::present()
{
    if (isStereo() && gViewerWindow && gViewerWindow->getWindow())
    {
        gViewerWindow->getWindow()->swapBuffers();
    }
}

void SpatiandStereo::listen()
{
    static const char* fd_text = getenv("SPATIAND_CONTROL_FD");
    if (!fd_text || !fd_text[0])
    {
        return;
    }
    static const int fd = atoi(fd_text);
    char buffer[128];
    for (;;)
    {
        ssize_t n = recv(fd, buffer, sizeof(buffer) - 1, MSG_DONTWAIT);
        if (n <= 0)
        {
            break;
        }
        buffer[n] = 0;
        unsigned width = 0, height = 0;
        if (sscanf(buffer, "set_render_size %u %u", &width, &height) == 2 && width > 0 && height > 0)
        {
            if (width != sRenderWidth || height != sRenderHeight)
            {
                sRenderWidth = width;
                sRenderHeight = height;
                LL_INFOS("Spatiand") << "spatiand wants the picture at " << width << "x" << height << LL_ENDL;
            }
        }
        else if (!strncmp(buffer, "set_glasses ", 12))
        {
            setRoom(buffer[12] != '0');
        }
        else
        {
            LL_WARNS("Spatiand") << "spatiand-host said something this viewer does not know: " << buffer << LL_ENDL;
        }
    }
    if (isStereo())
    {
        askForSize();
    }
}

void SpatiandStereo::askForSize()
{
    if (!isStereo() || !gViewerWindow || !gViewerWindow->getWindow())
    {
        return;
    }
    U32 width = sRenderWidth;
    U32 height = sRenderHeight;
    if (!width || !height)
    {
        // Nothing said yet: two eyes the size of the window as it was.
        if (sAskedWidth)
        {
            return;
        }
        width = gViewerWindow->getWindowWidthRaw() * 2;
        height = gViewerWindow->getWindowHeightRaw();
    }
    // Asked once per size, not every frame: a resize takes a round trip through the compositor,
    // and asking again meanwhile would only queue more of them.
    static LLFrameTimer since_asked;
    if (width == sAskedWidth && height == sAskedHeight)
    {
        // Unless something else has resized the window since -- a session coming back after a
        // dropout once shrank it to 1280x800, and each eye to 640 wide, for good. Asked again,
        // but only once the last request has had time to arrive.
        LLCoordWindow size;
        if (since_asked.getElapsedTimeF32() < 2.f || !gViewerWindow->getWindow()->getSize(&size)
            || ((U32)size.mX == width && (U32)size.mY == height))
        {
            return;
        }
        LL_INFOS("Spatiand") << "the window was made " << size.mX << "x" << size.mY
                             << " from elsewhere; asking for the two eyes' size again" << LL_ENDL;
    }
    since_asked.reset();
    sAskedWidth = width;
    sAskedHeight = height;
    LL_INFOS("Spatiand") << "asking for a window of " << width << "x" << height
                         << " to put two " << (width / 2) << "x" << height << " eyes in" << LL_ENDL;
    gViewerWindow->getWindow()->setSize(LLCoordWindow(width, height));
}

void SpatiandStereo::beginFrame()
{
    sTurned = false;
    if (!isStereo())
    {
        return;
    }
    LLViewerCamera* camera = LLViewerCamera::getInstance();
    sAimAt = camera->getAtAxis();
    sAimLeft = camera->getLeftAxis();
    sAimUp = camera->getUpAxis();
    sViewAt = sAimAt;
    sViewLeft = sAimLeft;
    sViewUp = sAimUp;
    turnByHead(sViewAt, sViewLeft, sViewUp);
    sFrameView = camera->getView();
    sFrameAspect = camera->getAspect();
    // The chrome's safe area depends on the field of view (see arrangeCanvas), which is only
    // settled once the glasses have said what theirs is.
    static F32 arranged_view = 0.f;
    if (fabsf(sFrameView - arranged_view) > 0.001f)
    {
        arranged_view = sFrameView;
        arrangeCanvas();
    }
    keepHeadersReachable();
    camera->setAxes(sViewAt, sViewLeft, sViewUp);
    // **The world is drawn at the origin.** Its place is the box in the middle of the canvas,
    // and that is where layout, picking and the pointer find it. But the renderer's passes do
    // not all honour a world view that is not at 0,0 -- post effects land at the corner and the
    // box shows half a world -- so for the eye passes the world view is an eye-sized rect at
    // the origin of an eye-sized target, which is exactly what the renderer was built for.
    sBoxRaw = gViewerWindow->getWorldViewRectRaw();
    gViewerWindow->setWorldViewRectRawForDrawing(LLRect(0, sBoxRaw.getHeight(), sBoxRaw.getWidth(), 0));
    sTurned = true;
    sFrameKnown = true;
}

void SpatiandStereo::endFrame()
{
    if (!sTurned)
    {
        return;
    }
    sTurned = false;
    gViewerWindow->setWorldViewRectRawForDrawing(sBoxRaw);
    LLViewerCamera* camera = LLViewerCamera::getInstance();
    camera->setAxes(sAimAt, sAimLeft, sAimUp);
    // And the matrices that code outside drawing projects through -- a floater opened beside
    // an object, a drag -- to the aim's, from the middle of the head, as setPerspective builds
    // them. Otherwise they would still be the last eye's, turned by the head.
    glm::mat4 modelview(glm::make_mat4((GLfloat*) OGL_TO_CFR_ROTATION));
    GLfloat transform[16];
    camera->getOpenGLTransform(transform);
    modelview *= glm::make_mat4(transform);
    set_current_modelview(modelview);
}

namespace
{
    // The box as it is now: while the eyes are drawn the world view is moved to the origin,
    // and SpatiandStereo remembers where it really is.
    LLRect box_now(const LLRect& remembered)
    {
        return SpatiandStereo::currentEye() != SpatiandStereo::NO_EYE
                   ? remembered
                   : gViewerWindow->getWorldViewRectRaw();
    }
}

bool SpatiandStereo::canvasToAim(F32 x, F32 y, F32& forward, F32& right, F32& up)
{
    if (!gViewerWindow || sFrameView <= 0.f || sFrameAspect <= 0.f)
    {
        return false;
    }
    const LLRect box = box_now(sBoxRaw);
    if (box.getWidth() <= 0 || box.getHeight() <= 0)
    {
        return false;
    }
    const F32 tan_v = tanf(sFrameView * 0.5f);
    const F32 half_h = atanf(tan_v * sFrameAspect);
    // The box spans the view's own angle across and its own tangent up and down, so the
    // middle of the canvas is exactly the view.
    const F32 angle = (x - (box.mLeft + box.mRight) * 0.5f) / (box.getWidth() * 0.5f) * half_h;
    const F32 height = (y - (box.mBottom + box.mTop) * 0.5f) / (box.getHeight() * 0.5f) * tan_v;
    const F32 limit = 89.f * DEG_TO_RAD;
    const F32 a = llclamp(angle, -limit, limit);
    forward = cosf(a);
    right = sinf(a);
    up = height;
    return true;
}

bool SpatiandStereo::aimToCanvas(F32 forward, F32 right, F32 up, F32& x, F32& y)
{
    if (!gViewerWindow || sFrameView <= 0.f || sFrameAspect <= 0.f)
    {
        return false;
    }
    const LLRect box = box_now(sBoxRaw);
    const F32 level = sqrtf(forward * forward + right * right);
    if (box.getWidth() <= 0 || box.getHeight() <= 0 || level < 1e-4f)
    {
        return false;
    }
    const F32 angle = atan2f(right, forward);
    if (fabsf(angle) > 89.f * DEG_TO_RAD)
    {
        // Behind the wearer: the cylinder has no place there.
        return false;
    }
    const F32 tan_v = tanf(sFrameView * 0.5f);
    const F32 half_h = atanf(tan_v * sFrameAspect);
    x = (box.mLeft + box.mRight) * 0.5f + angle / half_h * box.getWidth() * 0.5f;
    y = (box.mBottom + box.mTop) * 0.5f + (up / level) / tan_v * box.getHeight() * 0.5f;
    return true;
}

bool SpatiandStereo::layoutDirection(S32 x, S32 y, LLVector3& direction)
{
    if (!isStereo() || !sFrameKnown || !gViewerWindow)
    {
        return false;
    }
    const LLVector2 scale = gViewerWindow->getDisplayScale();
    F32 forward, right, up;
    if (!canvasToAim(x * scale.mV[VX], y * scale.mV[VY], forward, right, up))
    {
        return false;
    }
    // The camera between frames is the aim; during an eye pass it is turned by the head, and
    // the aim is the one remembered for the frame.
    LLViewerCamera* camera = LLViewerCamera::getInstance();
    const bool in_pass = sCurrentEye != NO_EYE;
    const LLVector3 at = in_pass ? sAimAt : camera->getAtAxis();
    const LLVector3 left = in_pass ? sAimLeft : camera->getLeftAxis();
    const LLVector3 axis_up = in_pass ? sAimUp : camera->getUpAxis();
    direction = at * forward - left * right + axis_up * up;
    direction.normVec();
    return true;
}

bool SpatiandStereo::mapCursor(S32& x, S32& y, bool to_layout)
{
    if (!isStereo() || !sFrameKnown || !gViewerWindow)
    {
        return false;
    }
    // The view is one eye, the size of the box; the layout is the canvas around it.
    const LLRect box = gViewerWindow->getWorldViewRectRaw();
    const F32 width = (F32)box.getWidth();
    const F32 height = (F32)box.getHeight();
    const F32 canvas_height = (F32)gViewerWindow->getWindowHeightRaw();
    if (width <= 0.f || height <= 0.f || sFrameView <= 0.f || sFrameAspect <= 0.f)
    {
        return false;
    }
    // A pixel of the view is a direction through the head's field of view; the same direction
    // on the aim's cylinder is the place in the layout. Both share the middle of the head, so
    // a click past the edge of the panel still casts the right ray into the world.
    const F32 tan_v = tanf(sFrameView * 0.5f);
    const F32 tan_h = tan_v * sFrameAspect;
    // **Steering by the mouse.** An application that steers by the mouse -- the Alt-drag
    // camera, mouselook -- hides the cursor, puts it back where it started after every
    // movement and reads only how far it went. Two things made that run away here:
    //
    // - Out through this mapping and back in, rounded to whole pixels both ways, "where it
    //   started" came back a pixel or more off: a movement every frame with the pointer still.
    // - The pointer is fixed to the head, so the same pixel is a different place on the canvas
    //   whenever the head moves, and every tremor of it was a drag -- each degree of the head
    //   about nine of the camera.
    //
    // So a warp is remembered, with the head as it was then, and while the cursor stays
    // hidden a position is read against both: the warp's own pixel is the warp's own place,
    // exactly, and only what the pointer itself does is movement.
    static bool anchored = false;
    static S32 anchor_view_x = 0, anchor_view_y = 0;
    static F32 anchor_canvas_x = 0.f, anchor_canvas_y = 0.f;
    static LLVector3 anchor_at, anchor_left, anchor_up;
    auto view_to_canvas = [&](F32 vx, F32 vy, const LLVector3& at, const LLVector3& left,
                              const LLVector3& up, F32& cx, F32& cy)
    {
        // Window coordinates: x from the left, y from the top.
        const F32 tx = ((vx + 0.5f) / width * 2.f - 1.f) * tan_h;
        const F32 ty = (1.f - (vy + 0.5f) / height * 2.f) * tan_v;
        const LLVector3 d = at - left * tx + up * ty;
        return aimToCanvas(d * sAimAt, -(d * sAimLeft), d * sAimUp, cx, cy);
    };
    if (to_layout)
    {
        const bool steering = anchored && gViewerWindow->getCursorHidden();
        const LLVector3& at = steering ? anchor_at : sViewAt;
        const LLVector3& left = steering ? anchor_left : sViewLeft;
        const LLVector3& up = steering ? anchor_up : sViewUp;
        F32 cx, cy;
        if (!view_to_canvas((F32)x, (F32)y, at, left, up, cx, cy))
        {
            return false;
        }
        F32 ax, ay;
        if (steering && view_to_canvas((F32)anchor_view_x, (F32)anchor_view_y, at, left, up, ax, ay))
        {
            cx = anchor_canvas_x + (cx - ax);
            cy = anchor_canvas_y + (cy - ay);
        }
        x = ll_round(cx - 0.5f);
        y = ll_round(canvas_height - cy - 0.5f);
        return true;
    }
    const F32 warp_canvas_x = (F32)x + 0.5f;
    const F32 warp_canvas_y = canvas_height - ((F32)y + 0.5f);
    F32 forward, right, up;
    if (!canvasToAim((F32)x + 0.5f, canvas_height - ((F32)y + 0.5f), forward, right, up))
    {
        return false;
    }
    const LLVector3 d = sAimAt * forward - sAimLeft * right + sAimUp * up;
    const F32 along = d * sViewAt;
    if (along <= 1e-4f)
    {
        // Behind the view: there is no pixel of it there.
        return false;
    }
    // Kept inside the view: a warp past its edge would leave the pointer against it, and
    // every further movement that way would be lost.
    const F32 ux = llclamp(-(d * sViewLeft) / along / tan_h, -0.98f, 0.98f);
    const F32 uy = llclamp((d * sViewUp) / along / tan_v, -0.98f, 0.98f);
    x = ll_round((ux + 1.f) * 0.5f * width - 0.5f);
    y = ll_round((1.f - uy) * 0.5f * height - 0.5f);
    anchored = true;
    anchor_view_x = x;
    anchor_view_y = y;
    anchor_canvas_x = warp_canvas_x;
    anchor_canvas_y = warp_canvas_y;
    anchor_at = sViewAt;
    anchor_left = sViewLeft;
    anchor_up = sViewUp;
    return true;
}

bool SpatiandStereo::viewCentre(S32& x, S32& y)
{
    if (!isStereo() || !sFrameKnown || !gViewerWindow)
    {
        return false;
    }
    const LLRect box = gViewerWindow->getWorldViewRectRaw();
    S32 cx = box.getWidth() / 2;
    S32 cy = box.getHeight() / 2;
    if (!mapCursor(cx, cy, true))
    {
        return false;
    }
    // Window coordinates from the top, raw, to UI coordinates from the bottom, scaled.
    const LLVector2 scale = gViewerWindow->getDisplayScale();
    x = ll_round(cx / scale.mV[VX]);
    y = ll_round((gViewerWindow->getWindowHeightRaw() - cy) / scale.mV[VY]);
    return true;
}

void SpatiandStereo::noteEyeMatrices(const F32* projection, const F32* modelview)
{
    if (!isStereo() || sCurrentEye == NO_EYE)
    {
        return;
    }
    memcpy(sEyeProjection, projection, sizeof(sEyeProjection));
    memcpy(sEyeModelview, modelview, sizeof(sEyeModelview));
    sEyeMatricesKnown = true;
}

bool SpatiandStereo::beginUI(ELayer layer)
{
    // Once a frame: the panel is the same for both eyes, and drawing it twice would also run
    // everything in the UI that counts frames twice (the HUD's zoom easing, for one).
    if (!isStereo() || sCurrentEye > 0 || !gViewerWindow)
    {
        return false;
    }
    if (layer == LAYER_FLOATERS)
    {
        sHudCovered = false;
        // Set again if the HUD is drawn; see hudVisibleFrame.
        sHudFrame = 0;
        // Which floater is active is settled here, once, for the whole frame: the two floater
        // layers and the cursor all have to agree on it.
        LLFloater* active = findActiveFloater();
        sActive = active ? active->getHandle() : LLHandle<LLFloater>();
        // Until its own layer is drawn this frame, if it is.
        sActiveDrawn = false;
    }
    if (layer == LAYER_ACTIVE && !sActive.get())
    {
        sActiveDrawn = false;
        return false;
    }
    LLRenderTarget*& target = (layer == LAYER_FLOATERS) ? sFloaterTarget
                            : (layer == LAYER_ACTIVE)   ? sActiveTarget
                                                        : sUITarget;
    const U32 width = gViewerWindow->getWindowWidthRaw();
    const U32 height = gViewerWindow->getWindowHeightRaw();
    if (!target)
    {
        target = new LLRenderTarget();
    }
    if (target->getWidth() != width || target->getHeight() != height)
    {
        target->release();
        // With depth, for the HUD attachments: they are objects, and sort by it.
        if (!target->allocate(width, height, GL_RGBA, true))
        {
            LL_WARNS("Spatiand") << "could not make a " << width << "x" << height
                                 << " target to lay the UI out in" << LL_ENDL;
            return false;
        }
    }
    target->bindTarget();
    // Alpha written too, and accumulated as coverage: it is what lets the world show through
    // wherever there is no UI, and only there -- an opaque floater has to stay opaque.
    gGL.setColorMask(true, true);
    LLRender::sLayerAlpha = true;
    gGL.setSceneBlendType(LLRender::BT_ALPHA);
    glClearColor(0.f, 0.f, 0.f, 0.f);
    {
        // Depth as well, for the HUD's objects: glClear leaves depth alone while depth writes
        // are off, and the UI keeps them off. Left uncleared, the HUD failed its depth test
        // against whatever was there and was never seen.
        LLGLDepthTest depth(GL_TRUE, GL_TRUE);
        LLGLDisable no_scissor(GL_SCISSOR_TEST);
        target->clear();
    }
    if (layer == LAYER_CHROME)
    {
        // Everything but the floaters, which are the other layer.
        LLView::sDrawSkip = gFloaterView;
    }
    return true;
}

void SpatiandStereo::endUI(ELayer layer)
{
    LLView::sDrawSkip = NULL;
    LLRenderTarget* target = (layer == LAYER_FLOATERS) ? sFloaterTarget
                           : (layer == LAYER_ACTIVE)   ? sActiveTarget
                                                       : sUITarget;
    gGL.flush();
    // Is there UI under the pointer? One pixel, read while the layer's target is still bound:
    // the cursor goes on the nearest layer that has something there, into the world if none.
    bool covered = false;
    {
        const LLCoordGL mouse = gViewerWindow->getCurrentMouse();
        const S32 x = ll_round(mouse.mX * gViewerWindow->getDisplayScale().mV[VX]);
        const S32 y = ll_round(mouse.mY * gViewerWindow->getDisplayScale().mV[VY]);
        if (x >= 0 && y >= 0 && x < (S32)target->getWidth() && y < (S32)target->getHeight())
        {
            U8 pixel[4] = { 0, 0, 0, 0 };
            glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
            covered = pixel[3] > 24;
        }
    }
    if (!sDumpDir.empty())
    {
        const S32 w = target->getWidth();
        const S32 h = target->getHeight();
        LLPointer<LLImageRaw> raw = new LLImageRaw(w, h, 4);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, raw->getData());
        LLPointer<LLImagePNG> png = new LLImagePNG;
        const char* name = layer == LAYER_FLOATERS ? "floaters" : layer == LAYER_ACTIVE ? "active" : "chrome";
        if (png->encode(raw, 0.f))
        {
            png->save(sDumpDir + "/" + name + ".png");
        }
        if (layer == LAYER_CHROME)
        {
            sDumpDir.clear(); // the last layer of the frame
        }
    }
    LLRender::sLayerAlpha = false;
    gGL.setSceneBlendType(LLRender::BT_ALPHA);
    target->flush();
    gGL.setColorMask(true, false);
    if (layer == LAYER_FLOATERS)
    {
        sPointerOnFloaters = covered;
        sFloatersDrawn = true;
    }
    else if (layer == LAYER_ACTIVE)
    {
        sActiveDrawn = true;
    }
    else
    {
        sPointerOnUI = covered;
        sUIDrawn = true;
    }
}

LLFloater* SpatiandStereo::findActiveFloater()
{
    if (!gFloaterView)
    {
        return NULL;
    }
    // A child of the floater view with focus anywhere inside it: a hosted floater's container
    // counts, since the container is what stands out.
    LLFloater* floater = gFloaterView->getFocusedFloater();
    if (!floater || !floater->getVisible() || floater->isMinimized())
    {
        return NULL;
    }
    return floater;
}

LLFloater* SpatiandStereo::floaterAt(const LLCoordGL& mouse)
{
    if (!gFloaterView || !gFloaterView->getVisible())
    {
        return NULL;
    }
    for (LLView* view : *gFloaterView->getChildList())
    {
        LLFloater* floater = dynamic_cast<LLFloater*>(view);
        if (floater && floater->getVisible() && floater->calcScreenRect().pointInRect(mouse.mX, mouse.mY))
        {
            return floater;
        }
    }
    return NULL;
}

void SpatiandStereo::drawFloaters(ELayer layer)
{
    if (!gFloaterView || !gViewerWindow)
    {
        return;
    }
    LLFloater* active = sActive.get();
    if (layer == LAYER_ACTIVE && !active)
    {
        return;
    }
    // What render_ui_2d and LLViewerWindow::draw do for the whole UI, for one branch of it.
    // The GL state first: without it blending is whatever the world left, and every
    // transparent panel inside a floater overwrote the floater's own coverage with its zero
    // alpha, so a focused window was see-through wherever it had an empty panel.
    LLGLSUIDefault gls_ui;
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    // And alpha written: the HUD drawn just before switches it off on its way out, and a layer
    // with no alpha has no coverage -- its colour is then simply added to the world, a pale
    // haze where a window should be.
    gGL.setColorMask(true, true);
    gViewerWindow->setup2DRender();
    LLView::sDirtyRect = gViewerWindow->getWindowRectScaled();
    LLView::sIsDrawing = true;
    gUIProgram.bind();
    gGL.color4f(1.f, 1.f, 1.f, 1.f);
    gGL.matrixMode(LLRender::MM_MODELVIEW);
    gGL.pushMatrix();
    gGL.loadIdentity();
    LLUI::pushMatrix();
    gGL.scaleUI(gViewerWindow->getDisplayScale().mV[VX], gViewerWindow->getDisplayScale().mV[VY], 1.f);
    if (layer == LAYER_ACTIVE)
    {
        LLView::sDrawOnly = active;
    }
    else
    {
        LLView::sDrawOnly = gFloaterView;
        LLView::sDrawSkip = active;
    }
    gViewerWindow->getRootView()->draw();
    LLView::sDrawOnly = NULL;
    LLView::sDrawSkip = NULL;
    LLUI::popMatrix();
    gGL.popMatrix();
    gUIProgram.unbind();
    LLView::sIsDrawing = false;
}

void SpatiandStereo::drawUI()
{
    if (!sEyeMatricesKnown || !sFrameKnown)
    {
        return;
    }
    // How far in front of the aim each layer stands. Its size follows, so it fills the aim's
    // view exactly; the distance only decides where the eyes converge on it -- nearer than the
    // avatar, so the UI is never seen behind what it is about, and the chrome nearer still.
    static LLCachedControl<F32> panel_distance(gSavedSettings, "SpatiWorldPanelDistance", 1.5f);
    static LLCachedControl<F32> chrome_distance(gSavedSettings, "SpatiWorldChromeDistance", 1.2f);
    static LLCachedControl<F32> active_distance(gSavedSettings, "SpatiWorldActiveDistance", 1.35f);
    if (sFloatersDrawn && sFloaterTarget)
    {
        drawLayer(sFloaterTarget, llclamp((F32)panel_distance, 0.5f, 100.f));
    }
    if (sActiveDrawn && sActiveTarget)
    {
        drawLayer(sActiveTarget, llclamp((F32)active_distance, 0.4f, 100.f));
    }
    if (sUIDrawn && sUITarget)
    {
        drawLayer(sUITarget, llclamp((F32)chrome_distance, 0.4f, 100.f));
    }
}

void SpatiandStereo::drawLayer(LLRenderTarget* target, F32 distance)
{
    const F32 canvas_w = (F32)gViewerWindow->getWindowWidthRaw();
    const F32 canvas_h = (F32)gViewerWindow->getWindowHeightRaw();
    if (canvas_w <= 0.f || canvas_h <= 0.f || sBoxRaw.getWidth() <= 0 || sBoxRaw.getHeight() <= 0)
    {
        return;
    }
    const LLVector3 origin = LLViewerCamera::getInstance()->getOrigin();

    gGL.matrixMode(LLRender::MM_PROJECTION);
    gGL.pushMatrix();
    gGL.loadMatrix(sEyeProjection);
    gGL.matrixMode(LLRender::MM_MODELVIEW);
    gGL.pushMatrix();
    gGL.loadMatrix(sEyeModelview);

    {
        LLGLDepthTest no_depth(GL_FALSE, GL_FALSE);
        LLGLDisable no_cull(GL_CULL_FACE);
        LLGLEnable blend(GL_BLEND);
        // What the UI drew into a clear target is already multiplied by its own alpha; so is
        // the fade, which scales colour and alpha alike.
        gGL.blendFunc(LLRender::BF_ONE, LLRender::BF_ONE_MINUS_SOURCE_ALPHA);
        gUIProgram.bind();
        gGL.getTexUnit(0)->bind(target);
        gGL.getTexUnit(0)->setTextureFilteringOption(LLTexUnit::TFO_BILINEAR);

        // The cylinder, in strips: enough columns that its curve is smooth at a metre and a
        // half, and rows for the fade. The canvas melts away at its edges rather than ending
        // on a line, so a window pushed partly past it fades out instead of being cut off,
        // and the edge of the UI is never a frame around the world.
        const S32 COLUMNS = 96;
        const S32 ROWS = 12;
        const F32 FADE_ACROSS = 0.04f;
        const F32 FADE_UP = 0.07f;
        auto fade = [](F32 t, F32 edge)
        {
            const F32 f = llclamp(llmin(t, 1.f - t) / edge, 0.f, 1.f);
            return f * f * (3.f - 2.f * f);
        };
        const LLVector3 right = -sAimLeft;
        for (S32 row = 0; row < ROWS; ++row)
        {
            gGL.begin(LLRender::TRIANGLE_STRIP);
            for (S32 column = 0; column <= COLUMNS; ++column)
            {
                const F32 u = (F32)column / COLUMNS;
                for (S32 k = 1; k >= 0; --k)
                {
                    const F32 v = (F32)(row + k) / ROWS;
                    F32 forward = 1.f, across = 0.f, up = 0.f;
                    canvasToAim(u * canvas_w, v * canvas_h, forward, across, up);
                    const LLVector3 point =
                        origin + (sAimAt * forward + right * across + sAimUp * up) * distance;
                    const F32 a = fade(u, FADE_ACROSS) * fade(v, FADE_UP);
                    gGL.color4f(a, a, a, a);
                    gGL.texCoord2f(u, v);
                    gGL.vertex3fv(point.mV);
                }
            }
            gGL.end();
        }
        gGL.flush();
        gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
        gUIProgram.unbind();
        gGL.setSceneBlendType(LLRender::BT_ALPHA);
    }

    gGL.matrixMode(LLRender::MM_PROJECTION);
    gGL.popMatrix();
    gGL.matrixMode(LLRender::MM_MODELVIEW);
    gGL.popMatrix();
}

void SpatiandStereo::canvasFor(S32 eye_width, S32 eye_height, S32& width, S32& height)
{
    sEyeWidth = eye_width;
    sEyeHeight = eye_height;
    static LLCachedControl<F32> canvas_width(gSavedSettings, "SpatiWorldCanvasWidth", 3.f);
    static LLCachedControl<F32> canvas_height(gSavedSettings, "SpatiWorldCanvasHeight", 1.6f);
    // Even margins, so the box sits exactly in the middle.
    width = eye_width + 2 * ll_round(eye_width * (llclamp((F32)canvas_width, 1.f, 4.f) - 1.f) * 0.5f);
    height = eye_height + 2 * ll_round(eye_height * (llclamp((F32)canvas_height, 1.f, 4.f) - 1.f) * 0.5f);
    LLWindow::sLayoutHeight = height;
}

LLRect SpatiandStereo::boxRaw(const LLRect& canvas_raw)
{
    if (sEyeWidth <= 0 || sEyeHeight <= 0)
    {
        // No eye yet: the window has not been through handleResize in stereo.
        return canvas_raw;
    }
    const S32 width = llmin(sEyeWidth, canvas_raw.getWidth());
    const S32 height = llmin(sEyeHeight, canvas_raw.getHeight());
    const S32 left = canvas_raw.mLeft + (canvas_raw.getWidth() - width) / 2;
    const S32 bottom = canvas_raw.mBottom + (canvas_raw.getHeight() - height) / 2;
    return LLRect(left, bottom + height, left + width, bottom);
}

void SpatiandStereo::arrangeCanvas()
{
    if (!isStereo() || !gViewerWindow || sEyeWidth <= 0)
    {
        return;
    }
    LLView* main_view = gViewerWindow->getMainView();
    if (!main_view)
    {
        return;
    }
    const LLRect canvas = main_view->getLocalRect();
    LLRect box = LLViewerWindow::calcScaledRect(boxRaw(gViewerWindow->getWindowRectRaw()),
                                                gViewerWindow->getDisplayScale());
    // **Where the chrome is whole in both eyes.** The canvas is a cylinder, and a cylinder seen
    // through a flat view bows away from it at the top and bottom towards the sides -- by
    // 1/cos of the angle across, six per cent at the edge of these glasses -- so a menu bar at
    // the very top of the box lost its ends. And each eye sees the chrome's layer shifted by
    // half the distance between the eyes, which took the first menu off one eye and the last
    // off the other. The box's chrome is kept inside both.
    {
        F32 view = sFrameView;
        F32 aspect = sFrameAspect;
        if (view <= 0.f || aspect <= 0.f)
        {
            view = LLViewerCamera::getInstance()->getView();
            aspect = LLViewerCamera::getInstance()->getAspect();
        }
        static LLCachedControl<F32> chrome_distance(gSavedSettings, "SpatiWorldChromeDistance", 1.2f);
        const F32 half_h = atanf(tanf(view * 0.5f) * aspect);
        const F32 shift = atanf(sEyeSeparation * 0.5f / llclamp((F32)chrome_distance, 0.4f, 100.f));
        if (half_h > 0.f)
        {
            const S32 inset_x = ll_round(box.getWidth() * 0.5f * shift / half_h);
            const S32 inset_y = ll_round(box.getHeight() * 0.5f * (1.f - cosf(half_h)));
            box.stretch(-inset_x, -inset_y);
        }
    }

    // What must never be lost goes in the box: the menu bar, the world's panel with its
    // toolbars and chat bar, and the navigation bar.
    sChromeBox = box;
    if (LLView* view = main_view->findChildView("menu_stack", false))
    {
        view->setFollows(FOLLOWS_NONE);
        view->setShape(box);
    }
    // The menus too, but by where they may open rather than where their holder is: the holder
    // spans the canvas at its origin, as it spans the window in a flat viewer, so a menu opened
    // at a point on the canvas -- a right click in the world -- opens there. Moved into the box,
    // every such menu came out shifted by the box's offset and was then pushed back inside it,
    // far from the pointer. LLViewerMenuHolderGL::getMenuRect keeps them in the box.
    if (LLView* holder = main_view->findChildView("Menu Holder", false))
    {
        holder->setFollowsAll();
        holder->setShape(canvas);
    }
    if (LLView* nav = main_view->findChildView("navigation_bar", false))
    {
        // Where the default layout has it: under the menu bar, the width of the view.
        LLRect rect = nav->getRect();
        const S32 height = rect.getHeight();
        rect.setLeftTopAndSize(box.mLeft, box.mTop - 19, box.getWidth(), height);
        nav->setFollows(FOLLOWS_NONE);
        nav->setShape(rect);
    }
    if (LLView* mini = main_view->findChildView("progress_view_mini", false))
    {
        LLRect rect = mini->getRect();
        rect.setLeftTopAndSize(box.getCenterX() - rect.getWidth() / 2, box.mBottom + 78,
                               rect.getWidth(), rect.getHeight());
        mini->setFollows(FOLLOWS_NONE);
        mini->setShape(rect);
    }

    // The floaters get the whole canvas. Their view lives inside the world's panel, which
    // clips to the box, so it is lifted out onto the main view -- above the toolbars, below
    // everything that has to stay on top of a floater.
    if (gFloaterView)
    {
        if (gFloaterView->getParent() != main_view)
        {
            if (LLView* parent = gFloaterView->getParent())
            {
                parent->removeChild(gFloaterView);
            }
            main_view->addChild(gFloaterView);
            static const char* above_floaters[] = {
                "snapshot_floater_view_holder", "popup_holder", "hint_holder", "progress_view",
                "progress_view_mini", "Menu Holder", "tooltip view" };
            for (const char* name : above_floaters)
            {
                if (LLView* view = main_view->findChildView(name, false))
                {
                    main_view->sendChildToFront(view);
                }
            }
            LL_INFOS("Spatiand") << "floaters may go anywhere on a " << canvas.getWidth() << "x"
                                 << canvas.getHeight() << " canvas; the view is the "
                                 << box.getWidth() << "x" << box.getHeight() << " in its middle"
                                 << LL_ENDL;
        }
        gFloaterView->setFollowsAll();
        gFloaterView->setShape(canvas);
    }
}

bool SpatiandStereo::chromeBox(LLRect& box)
{
    if (!isStereo() || sChromeBox.isEmpty())
    {
        return false;
    }
    box = sChromeBox;
    return true;
}

void SpatiandStereo::keepHeadersReachable()
{
    if (!isStereo() || !gViewerWindow || !gFloaterView)
    {
        return;
    }
    LLView* main_view = gViewerWindow->getMainView();
    if (!main_view)
    {
        return;
    }
    // What stands in front of the floaters and takes their clicks, in screen coordinates.
    std::vector<LLRect> chrome;
    const LLView* stack = main_view->findChildView("menu_stack", false);
    if (gMenuBarView && gMenuBarView->isInVisibleChain())
    {
        // The whole row: the status bar shares it, to the right of the menus.
        LLRect row = gMenuBarView->calcScreenRect();
        if (stack)
        {
            const LLRect box = stack->calcScreenRect();
            row.mLeft = box.mLeft;
            row.mRight = box.mRight;
        }
        chrome.push_back(row);
    }
    if (const LLView* nav = main_view->findChildView("navigation_bar", false))
    {
        if (nav->isInVisibleChain())
        {
            chrome.push_back(nav->calcScreenRect());
        }
    }
    if (gToolBarView)
    {
        for (int i = LLToolBarEnums::TOOLBAR_FIRST; i <= LLToolBarEnums::TOOLBAR_LAST; ++i)
        {
            LLToolBar* bar = gToolBarView->getToolbar((LLToolBarEnums::EToolBarLocation)i);
            if (bar && bar->hasButtons() && bar->isInVisibleChain())
            {
                chrome.push_back(bar->calcScreenRect());
            }
        }
    }
    if (chrome.empty())
    {
        return;
    }
    const LLRect canvas = gFloaterView->calcScreenRect();

    for (LLView* view : *gFloaterView->getChildList())
    {
        LLFloater* floater = dynamic_cast<LLFloater*>(view);
        if (!floater || !floater->getVisible() || floater->isMinimized() || floater->getIsChrome()
            || gFocusMgr.childHasMouseCapture(floater))
        {
            continue;
        }
        const S32 header_height = floater->getHeaderHeight();
        if (header_height <= 0)
        {
            continue;
        }
        const LLRect whole = floater->calcScreenRect();
        LLRect header = whole;
        header.mBottom = header.mTop - header_height;
        // How much of the title bar is still there to take hold of. A bar that covers half its
        // height or more hides that stretch of it; a toolbar a few buttons wide across one end
        // leaves the rest, and moving the floater for that would only be moving it for nothing.
        std::vector<std::pair<S32, S32>> hidden;
        const LLRect* worst = NULL;
        S32 worst_width = 0;
        for (const LLRect& bar : chrome)
        {
            const S32 over = llmin(header.mTop, bar.mTop) - llmax(header.mBottom, bar.mBottom);
            const S32 left = llmax(header.mLeft, bar.mLeft);
            const S32 right = llmin(header.mRight, bar.mRight);
            if (over * 2 < header_height || right <= left)
            {
                continue;
            }
            hidden.emplace_back(left, right);
            if (right - left > worst_width)
            {
                worst_width = right - left;
                worst = &bar;
            }
        }
        if (!worst)
        {
            continue;
        }
        std::sort(hidden.begin(), hidden.end());
        S32 covered = 0, reach = header.mLeft;
        for (const auto& [left, right] : hidden)
        {
            covered += llmax(0, right - llmax(left, reach));
            reach = llmax(reach, right);
        }
        const S32 GRAB = 60;
        if (header.getWidth() - covered >= llmin(GRAB, header.getWidth()))
        {
            continue;
        }
        const LLRect& bar = *worst;
        // Clear of it towards the middle of the view, where it can be seen and reached: under
        // the menu bar, above the bottom toolbar, in from a side one. If that would take the
        // floater off the canvas, the shortest way clear that does not.
        const S32 moves[4][2] = {
            { 0, bar.mBottom - header.mTop },   // down, under it
            { 0, bar.mTop - header.mBottom },   // up, over it
            { bar.mLeft - header.mRight, 0 },   // left of it
            { bar.mRight - header.mLeft, 0 },   // right of it
        };
        auto fits = [&](S32 m)
        {
            LLRect moved = whole;
            moved.translate(moves[m][0], moves[m][1]);
            return moved.mLeft >= canvas.mLeft && moved.mRight <= canvas.mRight
                && moved.mBottom >= canvas.mBottom && moved.mTop <= canvas.mTop;
        };
        const LLRect middle = stack ? stack->calcScreenRect() : canvas;
        S32 best = bar.getWidth() >= bar.getHeight()
                       ? (bar.getCenterY() > middle.getCenterY() ? 0 : 1)
                       : (bar.getCenterX() < middle.getCenterX() ? 3 : 2);
        if (!fits(best))
        {
            best = -1;
            S32 best_length = S32_MAX;
            for (S32 m = 0; m < 4; ++m)
            {
                const S32 length = abs(moves[m][0]) + abs(moves[m][1]);
                if (fits(m) && length < best_length)
                {
                    best = m;
                    best_length = length;
                }
            }
        }
        if (best >= 0)
        {
            LL_INFOS("Spatiand") << "moved " << floater->getName() << " by " << moves[best][0] << ","
                                 << moves[best][1] << ": its title bar was under the chrome" << LL_ENDL;
            // As the wearer's own move: the floater remembers it.
            LLRect rect = floater->getRect();
            rect.translate(moves[best][0], moves[best][1]);
            floater->setShape(rect, true);
        }
    }
}

// The HUD's projection fills whatever viewport it gets; the viewport is the canvas, so the fit
// shrinks it to where the box is on the canvas, and everything past the box's edges is simply
// more of the same space. False when there is no box or canvas to fit to.
static bool hud_fit(const LLRect& box, glm::mat4& fit)
{
    const F32 canvas_w = (F32)gViewerWindow->getWindowWidthRaw();
    const F32 canvas_h = (F32)gViewerWindow->getWindowHeightRaw();
    if (box.getWidth() <= 0 || box.getHeight() <= 0 || canvas_w <= 0.f || canvas_h <= 0.f)
    {
        return false;
    }
    const F32 sx = box.getWidth() / canvas_w;
    const F32 sy = box.getHeight() / canvas_h;
    const F32 cx = (box.getCenterX() / canvas_w) * 2.f - 1.f;
    const F32 cy = (box.getCenterY() / canvas_h) * 2.f - 1.f;
    fit = glm::translate(glm::vec3(cx, cy, 0.f)) * glm::scale(glm::vec3(sx, sy, 1.f));
    return true;
}

void SpatiandStereo::fitHudToCanvas()
{
    if (!isStereo() || !gViewerWindow)
    {
        return;
    }
    // About to be culled and drawn in this visibility frame.
    sHudFrame = (U32)LLDrawable::getCurrentFrame();
    glm::mat4 fit;
    if (!hud_fit(sBoxRaw, fit))
    {
        return;
    }
    glm::mat4 proj = fit * get_current_projection();
    gGL.matrixMode(LLRender::MM_PROJECTION);
    gGL.loadMatrix(glm::value_ptr(proj));
    set_current_projection(proj);
    gGL.matrixMode(LLRender::MM_MODELVIEW);
    glViewport(0, 0, (GLsizei)gViewerWindow->getWindowWidthRaw(), (GLsizei)gViewerWindow->getWindowHeightRaw());
}

void SpatiandStereo::fitHudProjection()
{
    glm::mat4 fit;
    if (!drawingPanel() || !gViewerWindow || !hud_fit(sBoxRaw, fit))
    {
        return;
    }
    gGL.multMatrix(glm::value_ptr(fit));
    glViewport(0, 0, (GLsizei)gViewerWindow->getWindowWidthRaw(), (GLsizei)gViewerWindow->getWindowHeightRaw());
}

bool SpatiandStereo::drawingPanel()
{
    return isStereo() && LLRender::sLayerAlpha;
}

bool SpatiandStereo::toViewBox(S32& x, S32& y)
{
    LLRect box;
    if (!hudBox(box))
    {
        return false;
    }
    x -= box.mLeft;
    y -= box.mBottom;
    return true;
}

U32 SpatiandStereo::hudVisibleFrame()
{
    return isStereo() ? sHudFrame : 0;
}

bool SpatiandStereo::hudBox(LLRect& box)
{
    if (!isStereo() || !gViewerWindow || sBoxRaw.isEmpty())
    {
        return false;
    }
    box = LLViewerWindow::calcScaledRect(sBoxRaw, gViewerWindow->getDisplayScale());
    return true;
}

void SpatiandStereo::coverHud()
{
    if (!isStereo() || !LLRender::sLayerAlpha || sHudCovered)
    {
        return;
    }
    sHudCovered = true;
    gGL.flush();
    gGL.matrixMode(LLRender::MM_PROJECTION);
    gGL.pushMatrix();
    gGL.loadIdentity();
    gGL.matrixMode(LLRender::MM_MODELVIEW);
    gGL.pushMatrix();
    gGL.loadIdentity();
    {
        // A quad over the whole target at the far plane, passing only where something nearer
        // was drawn, writing nothing but alpha.
        LLGLDepthTest depth(GL_TRUE, GL_FALSE, GL_GREATER);
        LLGLDisable no_blend(GL_BLEND);
        LLGLDisable no_cull(GL_CULL_FACE);
        gGL.setColorMask(false, true);
        gUIProgram.bind();
        gGL.getTexUnit(0)->bind(LLViewerFetchedTexture::sWhiteImagep);
        gGL.color4f(1.f, 1.f, 1.f, 1.f);
        gGL.begin(LLRender::TRIANGLE_STRIP);
        gGL.vertex3f(-1.f, -1.f, 1.f);
        gGL.vertex3f(1.f, -1.f, 1.f);
        gGL.vertex3f(-1.f, 1.f, 1.f);
        gGL.vertex3f(1.f, 1.f, 1.f);
        gGL.end();
        gGL.flush();
        gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
        gUIProgram.unbind();
        gGL.setColorMask(true, false);
    }
    gGL.matrixMode(LLRender::MM_PROJECTION);
    gGL.popMatrix();
    gGL.matrixMode(LLRender::MM_MODELVIEW);
    gGL.popMatrix();
}

void SpatiandStereo::dumpLayers(const std::string& dir)
{
    sDumpDir = dir;
}

void SpatiandStereo::drawCursor()
{
    if (!isStereo() || !sEyeMatricesKnown || !sFrameKnown || !gViewerWindow)
    {
        return;
    }
    // Only while the pointer is in use. spatiand's own reticle fades the same way, and a
    // cursor left where the pointer last was, after the wearer has moved on to another
    // window, would be a second pointer that means nothing.
    static LLCoordGL last_mouse;
    static LLFrameTimer since_moved;
    const LLCoordGL mouse = gViewerWindow->getCurrentMouse();
    if (mouse.mX != last_mouse.mX || mouse.mY != last_mouse.mY)
    {
        last_mouse = mouse;
        since_moved.reset();
    }
    const F32 idle = since_moved.getElapsedTimeF32();
    const F32 fade = idle < 3.f ? 1.f : llmax(0.f, 1.f - (idle - 3.f) / 0.5f);
    if (fade <= 0.f)
    {
        return;
    }

    // The pointer's direction: its place on the canvas, as a direction of the aim -- the same
    // cylinder the panel is drawn on.
    const F32 px = mouse.mX * gViewerWindow->getDisplayScale().mV[VX];
    const F32 py = mouse.mY * gViewerWindow->getDisplayScale().mV[VY];
    F32 forward, across, lift;
    if (!canvasToAim(px, py, forward, across, lift))
    {
        return;
    }
    // Level part of unit length, so it lands on a layer's cylinder when scaled by the
    // layer's distance.
    const LLVector3 along = sAimAt * forward - sAimLeft * across + sAimUp * lift;
    const LLVector3 origin = LLViewerCamera::getInstance()->getOrigin();

    static LLCachedControl<F32> panel_distance(gSavedSettings, "SpatiWorldPanelDistance", 1.5f);
    static LLCachedControl<F32> chrome_distance(gSavedSettings, "SpatiWorldChromeDistance", 1.2f);
    static LLCachedControl<F32> active_distance(gSavedSettings, "SpatiWorldActiveDistance", 1.35f);
    // On whatever is nearest under it. The chrome by what it drew there; a floater by its
    // rectangle, so a see-through part of one still holds the cursor at the window's depth
    // rather than letting it drop into the world behind; the HUD by what it drew.
    LLFloater* floater = sPointerOnUI ? NULL : floaterAt(mouse);
    LLVector3 point;
    if (sPointerOnUI)
    {
        point = origin + along * llclamp((F32)chrome_distance, 0.4f, 100.f);
    }
    else if (floater && sActiveDrawn && floater == sActive.get())
    {
        point = origin + along * llclamp((F32)active_distance, 0.4f, 100.f);
    }
    else if (floater || sPointerOnFloaters)
    {
        point = origin + along * llclamp((F32)panel_distance, 0.5f, 100.f);
    }
    else
    {
        LLVector3 direction = along;
        direction.normVec();
        F32 distance = 50.f;
        const LLPickInfo& hover = LLToolPie::getInstance()->getHoverPick();
        if (hover.isValid() && hover.mPickType != LLPickInfo::PICK_INVALID)
        {
            const LLVector3 hit = gAgent.getPosAgentFromGlobal(hover.mPosGlobal);
            const F32 hit_distance = (hit - origin).magVec();
            if (hit_distance > 0.1f)
            {
                distance = hit_distance;
            }
        }
        point = origin + direction * distance;
    }

    // Facing the camera, a constant angular size: a ring with a dark edge, readable on snow
    // and on night sky alike, and a dot in the middle for the exact spot.
    const F32 distance = (point - origin).magVec();
    const F32 radius = distance * tanf(0.45f * DEG_TO_RAD);
    const LLVector3 right = -LLViewerCamera::getInstance()->getLeftAxis() * radius;
    const LLVector3 up = LLViewerCamera::getInstance()->getUpAxis() * radius;

    gGL.matrixMode(LLRender::MM_PROJECTION);
    gGL.pushMatrix();
    gGL.loadMatrix(sEyeProjection);
    gGL.matrixMode(LLRender::MM_MODELVIEW);
    gGL.pushMatrix();
    gGL.loadMatrix(sEyeModelview);
    {
        LLGLDepthTest no_depth(GL_FALSE, GL_FALSE);
        LLGLDisable no_cull(GL_CULL_FACE);
        LLGLEnable blend(GL_BLEND);
        gGL.setSceneBlendType(LLRender::BT_ALPHA);
        gUIProgram.bind();
        gGL.getTexUnit(0)->bind(LLViewerFetchedTexture::sWhiteImagep);
        const S32 steps = 32;
        auto ring = [&](F32 inner, F32 outer, const LLColor4& colour)
        {
            gGL.color4fv(colour.mV);
            gGL.begin(LLRender::TRIANGLE_STRIP);
            for (S32 i = 0; i <= steps; ++i)
            {
                const F32 a = F_TWO_PI * i / steps;
                const F32 c = cosf(a);
                const F32 s = sinf(a);
                gGL.vertex3fv((point + right * (c * outer) + up * (s * outer)).mV);
                gGL.vertex3fv((point + right * (c * inner) + up * (s * inner)).mV);
            }
            gGL.end();
        };
        ring(0.62f, 1.18f, LLColor4(0.f, 0.f, 0.f, 0.55f * fade));
        ring(0.72f, 1.f, LLColor4(1.f, 1.f, 1.f, 0.95f * fade));
        ring(0.f, 0.2f, LLColor4(1.f, 1.f, 1.f, 0.95f * fade));
        gGL.flush();
        gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
        gUIProgram.unbind();
    }
    gGL.matrixMode(LLRender::MM_PROJECTION);
    gGL.popMatrix();
    gGL.matrixMode(LLRender::MM_MODELVIEW);
    gGL.popMatrix();
}
