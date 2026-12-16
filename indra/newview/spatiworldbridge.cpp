/**
 * @file spatiworldbridge.cpp
 * @brief A socket on this machine through which a coding tool reads and writes the scripts and
 * notecards in your objects, and hears what they say. See spatiworldbridge.h.
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * $/LicenseInfo$
 */

#include "llviewerprecompiledheaders.h"
#include <unordered_map>
#include <set>
#include "lldrawable.h"
#include "llface.h"
#include "llvovolume.h"
#include <atomic>
#include <thread>
#include "llsdutil.h"
#include "lllocalbitmaps.h"
#include "llmaterial.h"
#include "llviewerjoint.h"
#include "llavatarjointmesh.h"
#include "llpolymesh.h"
#include "llavatarappearancedefines.h"
#include "llskinningutil.h"
#include "llmeshrepository.h"
#include "llvolume.h"

#include "spatiworldbridge.h"

#include "fscommon.h"
#include "llagent.h"
#include "llagentwearables.h"
#include "llappearancemgr.h"
#include "lldbstrings.h"
#include "llfloatersidepanelcontainer.h"
#include "llfoldertype.h"
#include "llinventorymodelbackgroundfetch.h"
#include "llsidepanelappearance.h"
#include "llviewervisualparam.h"
#include "llviewerwearable.h"
#include "llwearabletype.h"
#include "llagentui.h"
#include "lltexteditor.h"
#include "llcombobox.h"
#include "llcheckboxctrl.h"
#include "llbutton.h"
#include "llviewercamera.h"
#include "llagentcamera.h"
#include "llchat.h"
#include "llassetstorage.h"
#include "llcallbacklist.h"
#include "llexperiencecache.h"
#include "llfilesystem.h"
#include "llfloaterperms.h"
#include "llfloaterreg.h"
#include "llfloatertools.h"
#include "llinventorydefines.h"
#include "llinventoryfunctions.h"
#include "llinventorymodel.h"
#include "llnotecard.h"
#include "llsdjson.h"
#include "llselectmgr.h"
#include "llstartup.h"
#include "lltooldraganddrop.h"
#include "lltoolcomp.h"
#include "lltoolgrab.h"
#include "lltoolmgr.h"
#include "lltoolpie.h"
#include "llviewerassettype.h"
#include "llviewerassetupload.h"
#include "llviewercontrol.h"
#include "llviewerinventory.h"
#include "llviewermenu.h"
#include "llviewerjointattachment.h"
#include "llviewerobjectlist.h"
#include "llviewerregion.h"
#include "llviewerwindow.h"
#include "llvoavatarself.h"
#include "llvoinventorylistener.h"
#include "llvolumemessage.h"
#include "llworld.h"
#include "material_codes.h"
#include "message.h"
#include "roles_constants.h"
#include "spatiandstereo.h"
#include "llbvhloader.h"
#include "lldatapacker.h"
#include "llfloatermodelpreview.h"
#include "llimagepng.h"
#include "llkeyframemotion.h"
#include "llmodel.h"
#include "llbvhconsts.h"
#include "vjlocalmesh.h"

#include <boost/json.hpp>

#include <cmath>

#include <algorithm>
#include <deque>
#include <sstream>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <set>

#if LL_LINUX || LL_DARWIN
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <unistd.h>
#define SPATIWORLD_BRIDGE_SOCKET 1
#endif

namespace
{

constexpr S32 BRIDGE_VERSION = 1;
// A request carries a whole script at most (64 KB of source in SL), so anything far past that is
// not a request.
constexpr size_t MAX_LINE = 4 * 1024 * 1024;
// What is kept of what your objects said, for whoever asks next.
constexpr size_t EVENTS_KEPT = 2000;

F64 now()
{
    return LLTimer::getElapsedSeconds();
}

//-------------------------------------------------------------------------------------------------
// Who asked, and the answer, later.

struct Client
{
    int fd = -1;
    std::string in;
    std::string out;
    // Came over HTTP (the network door only): its one answer goes back as a response, and the
    // connection is closed once that is sent.
    bool http = false;
    bool leaving = false;
    // Came through the network door while it asks a token, and has not given it yet.
    bool locked = false;
};

// An answer as an HTTP response; the connection closes after it.
std::string httpResponse(const char* status, const std::string& body)
{
    return std::string("HTTP/1.1 ") + status + "\r\nContent-Type: application/json\r\nContent-Length: "
        + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

std::map<U32, Client> sClients;
U32 sNextClient = 1;
int sListenFd = -1;
F64 sNextOpenTry = 0.0;

struct Asker
{
    U32 client = 0;
    LLSD id;
};

void answer(const Asker& asker, LLSD reply)
{
    auto it = sClients.find(asker.client);
    if (it == sClients.end())
    {
        return; // Gone meanwhile: nobody to tell.
    }
    reply["id"] = asker.id;
    if (!reply.has("ok"))
    {
        reply["ok"] = true;
    }
    std::string line = boost::json::serialize(LlsdToJson(reply));
    line += '\n';
    if (it->second.http)
    {
        if (it->second.leaving)
        {
            return; // One request, one answer.
        }
        it->second.out += httpResponse("200 OK", line);
        it->second.leaving = true;
        return;
    }
    it->second.out += line;
}

void fail(const Asker& asker, const std::string& why)
{
    LLSD reply;
    reply["ok"] = false;
    reply["error"] = why;
    answer(asker, reply);
}

// Things that answer once something has arrived from the region, or once it is too late to.
struct Wait
{
    F64 deadline;
    std::function<bool()> ready;
    std::function<void(bool timed_out)> then;
};
std::list<Wait> sWaits;

void waitFor(F32 seconds, std::function<bool()> ready, std::function<void(bool)> then)
{
    sWaits.push_back({ now() + seconds, std::move(ready), std::move(then) });
}

void runWaits()
{
    // A `then` may add waits of its own; they go on the end and are looked at next frame or
    // later in this pass, either is fine.
    for (auto it = sWaits.begin(); it != sWaits.end();)
    {
        bool done = it->ready();
        bool late = !done && now() > it->deadline;
        if (done || late)
        {
            auto then = std::move(it->then);
            it = sWaits.erase(it);
            then(late);
        }
        else
        {
            ++it;
        }
    }
}

//-------------------------------------------------------------------------------------------------
// What the viewer hears.

// The last few seconds of frame times, to say how smoothly the viewer is drawing.
std::deque<std::pair<F64, F64>> sFrames; // when, how long since the one before

void noteFrame()
{
    static F64 last = 0.0;
    const F64 t = now();
    if (last > 0.0)
    {
        sFrames.emplace_back(t, t - last);
    }
    last = t;
    while (!sFrames.empty() && t - sFrames.front().first > 5.0)
    {
        sFrames.pop_front();
    }
}

std::deque<LLSD> sEvents;
S64 sNextEvent = 1;

void keepEvent(LLSD event)
{
    event["seq"] = (LLSD::Integer)sNextEvent++;
    event["time"] = LLDate::now();
    sEvents.push_back(event);
    while (sEvents.size() > EVENTS_KEPT)
    {
        sEvents.pop_front();
    }
}

struct Named
{
    std::string name;
    F64 heard = 0.0;
};
std::map<LLUUID, Named> sNames;
std::map<LLUUID, F64> sNamesAsked;
std::map<LLUUID, F64> sNamesSelected;

// The region does not answer RequestObjectPropertiesFamily for the prims of a worn HUD. Selecting
// is answered for anything you own (it is how the edit tool learns names), and a select taken
// straight back again is what Area Search does. Never for something you have selected yourself:
// the deselect would take it out of your selection on the region.
void selectForName(LLViewerObject* object)
{
    if (LLSelectMgr::getInstance()->getSelection()->findNode(object))
    {
        return;
    }
    for (const char* message : { _PREHASH_ObjectSelect, _PREHASH_ObjectDeselect })
    {
        LLMessageSystem* msg = gMessageSystem;
        msg->newMessageFast(message);
        msg->nextBlockFast(_PREHASH_AgentData);
        msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
        msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
        msg->nextBlockFast(_PREHASH_ObjectData);
        msg->addU32Fast(_PREHASH_ObjectLocalID, object->getLocalID());
        msg->sendReliable(object->getRegion()->getHost());
    }
}

struct Running
{
    bool running = false;
    bool mono = true;
    U32 serial = 0; // bumped on every reply, so a wait can tell a fresh one
};
std::map<std::pair<LLUUID, LLUUID>, Running> sRunning;
U32 sRunningSerial = 0;

//-------------------------------------------------------------------------------------------------
// Objects.

LLViewerObject* ownedObject(const LLUUID& id, std::string& why)
{
    LLViewerObject* object = gObjectList.findObject(id);
    if (!object || object->isDead())
    {
        why = "no object " + id.asString() + " here: it has to be in this viewer's view, or worn";
        return nullptr;
    }
    if (object->isAvatar() || !object->permYouOwner())
    {
        why = "object " + id.asString() + " is not yours";
        return nullptr;
    }
    if (!object->getRegion())
    {
        why = "object " + id.asString() + " has no region";
        return nullptr;
    }
    return object;
}

void linkset(LLViewerObject* root, std::vector<LLPointer<LLViewerObject>>& prims)
{
    prims.push_back(root);
    for (const LLPointer<LLViewerObject>& child : root->getChildren())
    {
        if (child && !child->isAvatar() && !child->isDead())
        {
            prims.push_back(child);
        }
    }
}

std::string attachmentPointName(LLViewerObject* object, S32* point_out = nullptr)
{
    if (!object->isAttachment() || !isAgentAvatarValid())
    {
        return std::string();
    }
    S32 point = ATTACHMENT_ID_FROM_STATE(object->getAttachmentState());
    if (point_out)
    {
        *point_out = point;
    }
    auto it = gAgentAvatarp->mAttachmentPoints.find(point);
    return it != gAgentAvatarp->mAttachmentPoints.end() && it->second ? it->second->getName() : std::string();
}

std::string nameOf(LLViewerObject* object)
{
    auto it = sNames.find(object->getID());
    if (it != sNames.end())
    {
        return it->second.name;
    }
    if (object->isAttachment() && object->isRootEdit())
    {
        return object->getAttachmentItemName();
    }
    return std::string();
}

// The region names objects only when asked. Asked again after a while, in case one was renamed.
bool askNames(const std::vector<LLPointer<LLViewerObject>>& objects)
{
    bool all = true;
    const F64 t = now();
    for (const LLPointer<LLViewerObject>& object : objects)
    {
        auto heard = sNames.find(object->getID());
        if (heard != sNames.end() && t - heard->second.heard < 30.0)
        {
            continue;
        }
        all = false;
        auto asked = sNamesAsked.find(object->getID());
        if (asked != sNamesAsked.end() && t - asked->second < 5.0)
        {
            // Asked, and not answered: worn, most likely. Ask the other way, once a while.
            auto selected = sNamesSelected.find(object->getID());
            if ((object->isAttachment() || t - asked->second > 1.5)
                && (selected == sNamesSelected.end() || t - selected->second > 5.0))
            {
                sNamesSelected[object->getID()] = t;
                selectForName(object);
            }
            continue;
        }
        sNamesAsked[object->getID()] = t;
        LLMessageSystem* msg = gMessageSystem;
        msg->newMessageFast(_PREHASH_RequestObjectPropertiesFamily);
        msg->nextBlockFast(_PREHASH_AgentData);
        msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
        msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
        msg->nextBlockFast(_PREHASH_ObjectData);
        msg->addU32Fast(_PREHASH_RequestFlags, 0x0);
        msg->addUUIDFast(_PREHASH_ObjectID, object->getID());
        msg->sendReliable(object->getRegion()->getHost());
    }
    return all;
}

LLSD triple(const LLVector3& v)
{
    LLSD out = LLSD::emptyArray();
    out.append(ll_round(v.mV[VX] * 1000.f) / 1000.0);
    out.append(ll_round(v.mV[VY] * 1000.f) / 1000.0);
    out.append(ll_round(v.mV[VZ] * 1000.f) / 1000.0);
    return out;
}

LLSD describe(LLViewerObject* root)
{
    LLSD out;
    out["id"] = root->getID();
    out["name"] = nameOf(root);
    out["region"] = root->getRegion()->getName();
    std::vector<LLPointer<LLViewerObject>> prims;
    linkset(root, prims);
    out["prims"] = (LLSD::Integer)prims.size();
    std::string point = attachmentPointName(root);
    if (root->isAttachment())
    {
        out["attached"] = point;
        out["hud"] = root->isHUDAttachment();
    }
    else
    {
        out["position"] = triple(root->getPositionRegion());
        out["distance"] = ll_round(dist_vec(root->getPositionGlobal(), gAgent.getPositionGlobal()) * 10.0) / 10.0;
    }
    return out;
}

void ownedRoots(std::vector<LLPointer<LLViewerObject>>& roots)
{
    for (S32 i = 0; i < gObjectList.getNumObjects(); ++i)
    {
        LLViewerObject* object = gObjectList.getObject(i);
        if (!object || object->isDead() || object->isAvatar() || !object->getRegion())
        {
            continue;
        }
        if (!object->isRootEdit() || !object->permYouOwner())
        {
            continue;
        }
        if (object->isAttachment() && object->getAvatar() != gAgentAvatarp)
        {
            continue;
        }
        roots.push_back(object);
    }
}

//-------------------------------------------------------------------------------------------------
// A prim's contents, fetched afresh: a listing kept from before can name an asset that has since
// been replaced, and the asset store would then hand back the old text from its cache.

class ContentsWait : public LLVOInventoryListener
{
public:
    explicit ContentsWait(LLViewerObject* object)
    {
        registerVOInventoryListener(object, nullptr);
        object->dirtyInventory();
        requestVOInventory();
    }
    void inventoryChanged(LLViewerObject*, LLInventoryObject::object_list_t*, S32, void*) override
    {
        mDone = true;
    }
    bool mDone = false;
};

bool isWanted(const LLInventoryItem* item)
{
    return item && (item->getType() == LLAssetType::AT_LSL_TEXT || item->getType() == LLAssetType::AT_NOTECARD);
}

LLSD itemList(LLViewerObject* prim)
{
    LLSD items = LLSD::emptyArray();
    LLInventoryObject::object_list_t contents;
    prim->getInventoryContents(contents);
    for (const LLPointer<LLInventoryObject>& entry : contents)
    {
        const LLInventoryItem* item = dynamic_cast<const LLInventoryItem*>(entry.get());
        if (!isWanted(item) || item->getUUID().isNull())
        {
            continue;
        }
        LLSD out;
        out["id"] = item->getUUID();
        out["name"] = item->getName();
        out["type"] = item->getType() == LLAssetType::AT_LSL_TEXT ? "script" : "notecard";
        out["asset"] = item->getAssetUUID();
        const LLPermissions& perm = item->getPermissions();
        out["modify"] = gAgent.allowOperation(PERM_MODIFY, perm, GP_OBJECT_MANIPULATE);
        out["copy"] = gAgent.allowOperation(PERM_COPY, perm, GP_OBJECT_MANIPULATE);
        out["created"] = (LLSD::Integer)item->getCreationDate();
        items.append(out);
    }
    return items;
}

LLViewerInventoryItem* findItem(LLViewerObject* prim, const LLUUID& item_id)
{
    return dynamic_cast<LLViewerInventoryItem*>(prim->getInventoryObject(item_id));
}

LLViewerInventoryItem* findItemNamed(LLViewerObject* prim, const std::string& name, LLAssetType::EType type)
{
    LLInventoryObject::object_list_t contents;
    prim->getInventoryContents(contents);
    for (const LLPointer<LLInventoryObject>& entry : contents)
    {
        LLViewerInventoryItem* item = dynamic_cast<LLViewerInventoryItem*>(entry.get());
        if (item && item->getUUID().notNull() && item->getType() == type && item->getName() == name)
        {
            return item;
        }
    }
    return nullptr;
}

// Waits for the contents of several prims at once.
void fetchContents(const std::vector<LLPointer<LLViewerObject>>& prims, F32 seconds,
                   std::function<void(bool timed_out)> then)
{
    auto waits = std::make_shared<std::vector<std::shared_ptr<ContentsWait>>>();
    for (const LLPointer<LLViewerObject>& prim : prims)
    {
        waits->push_back(std::make_shared<ContentsWait>(prim));
    }
    waitFor(seconds,
            [waits]()
            {
                for (const auto& wait : *waits)
                {
                    if (!wait->mDone)
                    {
                        return false;
                    }
                }
                return true;
            },
            [waits, then](bool late) { then(late); });
}

//-------------------------------------------------------------------------------------------------
// Script and notecard text.

struct AssetAsk
{
    std::function<void(S32 status, const std::string& text, S32 embedded)> then;
};

void onAsset(const LLUUID& asset_id, LLAssetType::EType type, void* user_data, S32 status, LLExtStat)
{
    std::unique_ptr<AssetAsk> ask(static_cast<AssetAsk*>(user_data));
    std::string text;
    S32 embedded = 0;
    if (status == LL_ERR_NOERR)
    {
        LLFileSystem file(asset_id, type);
        S32 size = file.getSize();
        std::string buffer(size > 0 ? size : 0, '\0');
        if (size > 0)
        {
            file.read((U8*)&buffer[0], size);
        }
        if (type == LLAssetType::AT_NOTECARD)
        {
            LLNotecard notecard(LLNotecard::MAX_SIZE);
            std::istringstream stream(buffer);
            if (buffer.empty() || notecard.importStream(stream))
            {
                text = notecard.getText();
                embedded = (S32)notecard.getItems().size();
            }
            else
            {
                status = LL_ERR_ASSET_REQUEST_FAILED;
            }
        }
        else
        {
            // Scripts come with a NUL on the end.
            while (!buffer.empty() && buffer.back() == '\0')
            {
                buffer.pop_back();
            }
            text = buffer;
        }
    }
    ask->then(status, text, embedded);
}

std::string assetError(S32 status)
{
    switch (status)
    {
    case LL_ERR_INSUFFICIENT_PERMISSIONS:
        return "no permission to read it (it needs modify and copy)";
    case LL_ERR_ASSET_REQUEST_NOT_IN_DATABASE:
    case LL_ERR_FILE_EMPTY:
        return "the region has no text for it";
    default:
        return "could not fetch it (status " + std::to_string(status) + ")";
    }
}

void askRunning(LLViewerObject* prim, const LLUUID& item_id)
{
    LLMessageSystem* msg = gMessageSystem;
    msg->newMessageFast(_PREHASH_GetScriptRunning);
    msg->nextBlockFast(_PREHASH_Script);
    msg->addUUIDFast(_PREHASH_ObjectID, prim->getID());
    msg->addUUIDFast(_PREHASH_ItemID, item_id);
    msg->sendReliable(prim->getRegion()->getHost());
}

bool canReadWrite(LLViewerInventoryItem* item, std::string& why)
{
    const LLPermissions& perm = item->getPermissions();
    if (!gAgent.allowOperation(PERM_MODIFY, perm, GP_OBJECT_MANIPULATE))
    {
        why = "'" + item->getName() + "' is no-modify";
        return false;
    }
    if (!gAgent.allowOperation(PERM_COPY, perm, GP_OBJECT_MANIPULATE))
    {
        why = "'" + item->getName() + "' is no-copy, and the region only hands out the text of copyable items";
        return false;
    }
    return true;
}

void readItem(const Asker& asker, LLPointer<LLViewerObject> prim, const LLUUID& item_id)
{
    LLViewerInventoryItem* item = findItem(prim, item_id);
    if (!item || !isWanted(item))
    {
        fail(asker, "no script or notecard " + item_id.asString() + " in that prim (list its contents again)");
        return;
    }
    std::string why;
    if (!canReadWrite(item, why))
    {
        fail(asker, why);
        return;
    }
    const bool script = item->getType() == LLAssetType::AT_LSL_TEXT;
    U32 asked_serial = sRunningSerial;
    if (script)
    {
        askRunning(prim, item_id);
    }
    struct Result
    {
        bool have = false;
        F64 at = 0.0;
        S32 status = 0;
        std::string text;
        S32 embedded = 0;
    };
    auto result = std::make_shared<Result>();
    AssetAsk* ask = new AssetAsk;
    ask->then = [result](S32 status, const std::string& text, S32 embedded)
    {
        result->have = true;
        result->at = now();
        result->status = status;
        result->text = text;
        result->embedded = embedded;
    };
    gAssetStorage->getInvItemAsset(prim->getRegion()->getHost(), gAgent.getID(), gAgent.getSessionID(),
                                   item->getPermissions().getOwner(), prim->getID(), item->getUUID(),
                                   item->getAssetUUID(), item->getType(), &onAsset, ask, true);
    const LLUUID prim_id = prim->getID();
    const LLUUID asset = item->getAssetUUID();
    const std::string name = item->getName();
    waitFor(20.f,
            [result, script, prim_id, item_id, asked_serial]()
            {
                if (!result->have)
                {
                    return false;
                }
                if (!script)
                {
                    return true;
                }
                auto running = sRunning.find({ prim_id, item_id });
                return (running != sRunning.end() && running->second.serial > asked_serial) || now() - result->at > 3.0;
            },
            [asker, result, script, prim_id, item_id, asked_serial, asset, name](bool late)
            {
                if (!result->have)
                {
                    fail(asker, "the region did not send '" + name + "' in time");
                    return;
                }
                if (result->status != LL_ERR_NOERR)
                {
                    fail(asker, "'" + name + "': " + assetError(result->status));
                    return;
                }
                LLSD reply;
                reply["text"] = result->text;
                reply["asset"] = asset;
                reply["name"] = name;
                if (script)
                {
                    auto running = sRunning.find({ prim_id, item_id });
                    if (running != sRunning.end() && running->second.serial > asked_serial)
                    {
                        reply["running"] = running->second.running;
                        reply["mono"] = running->second.mono;
                    }
                }
                else
                {
                    reply["embedded"] = result->embedded;
                }
                answer(asker, reply);
            });
}

// Saving a script is compiling it: the answer carries the compiler's errors, if any.
void uploadScript(const Asker& asker, LLPointer<LLViewerObject> prim, const LLUUID& item_id,
                  const std::string& text, bool running, bool mono, const LLUUID& experience)
{
    std::string url = prim->getRegion()->getCapability("UpdateScriptTask");
    if (url.empty())
    {
        fail(asker, "this region cannot save scripts (no UpdateScriptTask)");
        return;
    }
    LLResourceUploadInfo::ptr_t info(std::make_shared<LLScriptAssetUpload>(
        prim->getID(), item_id, mono ? LLScriptAssetUpload::MONO : LLScriptAssetUpload::LSL2, running, experience, text,
        [asker, running, mono](LLUUID item_id, LLUUID task_id, LLUUID new_asset, LLSD response)
        {
            LLSD reply;
            reply["item"] = item_id;
            reply["asset"] = new_asset;
            reply["compiled"] = response["compiled"].asBoolean();
            reply["errors"] = response.has("errors") ? response["errors"] : LLSD::emptyArray();
            reply["running"] = running;
            reply["mono"] = mono;
            answer(asker, reply);
        },
        [asker](LLUUID, LLUUID, LLSD response, std::string reason)
        {
            fail(asker, "the region refused the script: " + reason);
            return true;
        }));
    LLViewerAssetUpload::EnqueueInventoryUpload(url, info);
}

void uploadNotecard(const Asker& asker, LLPointer<LLViewerObject> prim, const LLUUID& item_id, const std::string& text)
{
    std::string url = prim->getRegion()->getCapability("UpdateNotecardTaskInventory");
    if (url.empty())
    {
        fail(asker, "this region cannot save notecards in objects (no UpdateNotecardTaskInventory)");
        return;
    }
    LLNotecard notecard(LLNotecard::MAX_SIZE);
    notecard.setText(text);
    std::ostringstream buffer;
    notecard.exportStream(buffer);
    LLResourceUploadInfo::ptr_t info(std::make_shared<LLBufferedAssetUploadInfo>(
        prim->getID(), item_id, LLAssetType::AT_NOTECARD, buffer.str(),
        [asker](LLUUID item_id, LLUUID task_id, LLUUID new_asset, LLSD)
        {
            LLSD reply;
            reply["item"] = item_id;
            reply["asset"] = new_asset;
            answer(asker, reply);
        },
        [asker](LLUUID, LLUUID, LLSD, std::string reason)
        {
            fail(asker, "the region refused the notecard: " + reason);
            return true;
        }));
    LLViewerAssetUpload::EnqueueInventoryUpload(url, info);
}

// An existing item: for a script, its running state, Mono, and the Experience it was compiled
// with are kept, so saving it does not quietly stop it, turn it to LSL2, or drop its Experience.
void writeExisting(const Asker& asker, LLPointer<LLViewerObject> prim, const LLUUID& item_id, const std::string& text,
                   bool start = false)
{
    LLViewerInventoryItem* item = findItem(prim, item_id);
    if (!item || !isWanted(item))
    {
        fail(asker, "no script or notecard " + item_id.asString() + " in that prim (list its contents again)");
        return;
    }
    std::string why;
    if (!canReadWrite(item, why))
    {
        fail(asker, why);
        return;
    }
    if (item->getType() == LLAssetType::AT_NOTECARD)
    {
        uploadNotecard(asker, prim, item_id, text);
        return;
    }
    struct State
    {
        bool experience_known = false;
        LLUUID experience;
    };
    auto state = std::make_shared<State>();
    std::string url = prim->getRegion()->getCapability("GetMetadata");
    if (url.empty())
    {
        state->experience_known = true;
    }
    else
    {
        LLExperienceCache::instance().fetchAssociatedExperience(prim->getID(), item_id, url,
            [state](const LLSD& experience)
            {
                if (experience.has(LLExperienceCache::EXPERIENCE_ID))
                {
                    state->experience = experience[LLExperienceCache::EXPERIENCE_ID].asUUID();
                    state->experience_known = true;
                }
                else if (experience.has("error") && experience["error"].asInteger() == -1)
                {
                    state->experience_known = true; // asked, and it has none
                }
                // Any other failure leaves it unknown, and the save is refused.
            });
    }
    U32 asked_serial = sRunningSerial;
    askRunning(prim, item_id);
    const LLUUID prim_id = prim->getID();
    waitFor(10.f,
            [state, prim_id, item_id, asked_serial]()
            {
                auto running = sRunning.find({ prim_id, item_id });
                return state->experience_known && running != sRunning.end() && running->second.serial > asked_serial;
            },
            [asker, prim, state, prim_id, item_id, asked_serial, text, start](bool late)
            {
                if (!state->experience_known)
                {
                    // Saved without it, the script would lose its Experience for good.
                    fail(asker, "could not learn whether the script uses an Experience; not saved");
                    return;
                }
                bool running = true;
                bool mono = true;
                auto known = sRunning.find({ prim_id, item_id });
                if (known != sRunning.end() && known->second.serial > asked_serial)
                {
                    running = known->second.running;
                    mono = known->second.mono;
                }
                if (start)
                {
                    running = true; // a new script, made stopped
                }
                if (prim->isDead())
                {
                    fail(asker, "the object went away");
                    return;
                }
                uploadScript(asker, prim, item_id, text, running, mono, state->experience);
            });
}

// Waits until the prim lists an item of that name, then writes the text into it.
void writeOnceListed(const Asker& asker, LLPointer<LLViewerObject> prim, const std::string& name,
                     LLAssetType::EType type, const std::string& text)
{
    auto tries = std::make_shared<int>(0);
    auto contents = std::make_shared<std::shared_ptr<ContentsWait>>();
    auto last = std::make_shared<F64>(0.0);
    waitFor(20.f,
            [prim, name, type, tries, contents, last]()
            {
                if (prim->isDead())
                {
                    return true;
                }
                if (findItemNamed(prim, name, type))
                {
                    return true;
                }
                if (now() - *last > 1.0)
                {
                    *last = now();
                    *contents = std::make_shared<ContentsWait>(prim);
                }
                return false;
            },
            [asker, prim, name, type, text](bool late)
            {
                LLViewerInventoryItem* item = prim->isDead() ? nullptr : findItemNamed(prim, name, type);
                if (!item)
                {
                    fail(asker, "made '" + name + "', but it never showed up in the prim");
                    return;
                }
                writeExisting(asker, prim, item->getUUID(), text, type == LLAssetType::AT_LSL_TEXT);
            });
}

void createScript(const Asker& asker, LLPointer<LLViewerObject> prim, const std::string& name, const std::string& text)
{
    LLPermissions perm;
    perm.init(gAgent.getID(), gAgent.getID(), LLUUID::null, LLUUID::null);
    // Parameters are base, owner, everyone, group, next
    perm.initMasks(PERM_ALL, PERM_ALL, LLFloaterPerms::getEveryonePerms("Scripts"),
                   LLFloaterPerms::getGroupPerms("Scripts"), PERM_MOVE | LLFloaterPerms::getNextOwnerPerms("Scripts"));
    std::string desc;
    LLViewerAssetType::generateDescriptionFor(LLAssetType::AT_LSL_TEXT, desc);
    LLPointer<LLViewerInventoryItem> item = new LLViewerInventoryItem(
        LLUUID::null, LLUUID::null, perm, LLUUID::null, LLAssetType::AT_LSL_TEXT, LLInventoryType::IT_LSL, name, desc,
        LLSaleInfo::DEFAULT, LLInventoryItemFlags::II_FLAGS_NONE, time_corrected());
    // Made stopped: SL's default script would say "Hello, Avatar!" in open chat before the
    // real text arrives. It is started when its text is saved.
    prim->saveScript(item, false, true);
    writeOnceListed(asker, prim, name, LLAssetType::AT_LSL_TEXT, text);
}

// A notecard cannot be made inside an object directly: it is made in your inventory, copied in,
// and the copy left in your inventory goes to the Trash (as the build floater's New Notecard does).
void createNotecard(const Asker& asker, LLPointer<LLViewerObject> prim, const std::string& name, const std::string& text)
{
    const LLUUID folder = gInventory.findCategoryUUIDForType(LLFolderType::FT_NOTECARD);
    LLPointer<LLInventoryCallback> made = new LLBoostFuncInventoryCallback(
        [asker, prim, name, text](const LLUUID& new_id)
        {
            LLViewerInventoryItem* item = gInventory.getItem(new_id);
            if (!item || prim->isDead())
            {
                fail(asker, "could not make the notecard in your inventory");
                return;
            }
            LLToolDragAndDrop::dropInventory(prim, item, LLToolDragAndDrop::SOURCE_AGENT, gAgent.getID());
            change_item_parent(new_id, gInventory.findCategoryUUIDForType(LLFolderType::FT_TRASH));
            writeOnceListed(asker, prim, name, LLAssetType::AT_NOTECARD, text);
        });
    create_inventory_item(gAgent.getID(), gAgent.getSessionID(), folder, LLTransactionID::tnull, name, "",
                          LLAssetType::AT_NOTECARD, LLInventoryType::IT_NOTECARD, NO_INV_SUBTYPE,
                          PERM_ALL, made);
}

//-------------------------------------------------------------------------------------------------
// The requests.

void doStatus(const Asker& asker, const LLSD&)
{
    LLSD reply;
    reply["version"] = BRIDGE_VERSION;
    std::string name;
    LLAgentUI::buildFullname(name);
    reply["agent"] = name;
    reply["agent_id"] = gAgent.getID();
    if (LLViewerRegion* region = gAgent.getRegion())
    {
        reply["region"] = region->getName();
        reply["position"] = triple(gAgent.getPositionAgent() - region->getOriginAgent());
    }
    reply["room"] = SpatiandStereo::isStereo();
    if (!sFrames.empty())
    {
        F64 total = 0.0, worst = 0.0;
        for (const auto& frame : sFrames)
        {
            total += frame.second;
            worst = llmax(worst, frame.second);
        }
        reply["fps"] = ll_round(sFrames.size() / total * 10.0) / 10.0;
        reply["worst_frame_ms"] = ll_round(worst * 1000.0);
    }
    answer(asker, reply);
}

void doObjects(const Asker& asker, const LLSD&)
{
    std::vector<LLPointer<LLViewerObject>> roots;
    ownedRoots(roots);
    askNames(roots);
    waitFor(4.f, [roots]() { return askNames(roots); },
            [asker, roots](bool late)
            {
                LLSD list = LLSD::emptyArray();
                for (const LLPointer<LLViewerObject>& root : roots)
                {
                    if (!root->isDead())
                    {
                        list.append(describe(root));
                    }
                }
                LLSD reply;
                reply["objects"] = list;
                if (LLViewerObject* selected = LLSelectMgr::getInstance()->getSelection()->getFirstRootObject(true))
                {
                    reply["selected"] = selected->getRootEdit()->getID();
                }
                answer(asker, reply);
            });
}

void doContents(const Asker& asker, const LLSD& request)
{
    std::string why;
    LLViewerObject* object = ownedObject(request["object"].asUUID(), why);
    if (!object)
    {
        fail(asker, why);
        return;
    }
    LLPointer<LLViewerObject> root = object->getRootEdit();
    std::vector<LLPointer<LLViewerObject>> prims;
    linkset(root, prims);
    fetchContents(prims, 20.f,
        [asker, root, prims](bool late)
        {
            // And the prims' names, which the contents do not carry.
            waitFor(4.f, [prims]() { return askNames(prims); },
                [asker, root, prims, late](bool)
                {
                    if (root->isDead())
                    {
                        fail(asker, "the object went away");
                        return;
                    }
                    LLSD reply;
                    // Not at the top level: "id" there is the request's.
                    reply["object"] = describe(root);
                    LLSD list = LLSD::emptyArray();
                    for (const LLPointer<LLViewerObject>& prim : prims)
                    {
                        if (prim->isDead())
                        {
                            continue;
                        }
                        LLSD out;
                        out["id"] = prim->getID();
                        out["name"] = nameOf(prim);
                        out["root"] = (prim == root);
                        // Where it sits in the linkset: what tells same-named prims apart, and
                        // stays when the linkset is taken and rezzed again.
                        out["local"] = triple(prim == root ? LLVector3::zero : prim->getPosition());
                        out["items"] = itemList(prim);
                        list.append(out);
                    }
                    reply["prim_list"] = list;
                    // A prim without its name would be filed under the wrong folder, so the
                    // answer is incomplete rather than a guess.
                    bool unnamed = false;
                    for (const LLPointer<LLViewerObject>& prim : prims)
                    {
                        if (!prim->isDead() && sNames.find(prim->getID()) == sNames.end()
                            && !(prim == root && !nameOf(prim).empty()))
                        {
                            unnamed = true;
                        }
                    }
                    if (late || unnamed)
                    {
                        reply["incomplete"] = true;
                        reply["why"] = unnamed ? "the region has not told every prim's name yet" : "contents did not all arrive";
                    }
                    answer(asker, reply);
                });
        });
}

LLViewerObject* ownedPrim(const Asker& asker, const LLSD& request)
{
    std::string why;
    LLViewerObject* prim = ownedObject(request["prim"].asUUID(), why);
    if (!prim)
    {
        fail(asker, why);
    }
    return prim;
}

void doRead(const Asker& asker, const LLSD& request)
{
    LLPointer<LLViewerObject> prim = ownedPrim(asker, request);
    if (prim.isNull())
    {
        return;
    }
    const LLUUID item_id = request["item"].asUUID();
    if (request["listed"].asBoolean())
    {
        readItem(asker, prim, item_id);
        return;
    }
    // A listing kept from before can name an asset since replaced, which the asset store would
    // answer from its cache with the old text.
    fetchContents({ prim }, 20.f, [asker, prim, item_id](bool) { readItem(asker, prim, item_id); });
}

void doWrite(const Asker& asker, const LLSD& request)
{
    LLViewerObject* prim = ownedPrim(asker, request);
    if (!prim)
    {
        return;
    }
    const std::string text = request["text"].asString();
    if (request.has("item") && request["item"].asUUID().notNull())
    {
        // "running": true starts it whatever it was: a script stopped by a failed compile is
        // started again by the save that fixes it, as the script editor does.
        writeExisting(asker, prim, request["item"].asUUID(), text, request["running"].asBoolean());
        return;
    }
    const std::string name = request["name"].asString();
    const std::string type = request["type"].asString();
    if (name.empty() || name.size() > (size_t)DB_INV_ITEM_NAME_STR_LEN || name.find('|') != std::string::npos)
    {
        fail(asker, "'" + name + "' cannot be an item name (1 to 63 characters, no '|')");
        return;
    }
    const LLAssetType::EType asset = type == "script" ? LLAssetType::AT_LSL_TEXT : LLAssetType::AT_NOTECARD;
    if (type != "script" && type != "notecard")
    {
        fail(asker, "type is 'script' or 'notecard'");
        return;
    }
    if (findItemNamed(prim, name, asset))
    {
        fail(asker, "the prim already has '" + name + "'; write to its item id");
        return;
    }
    if (asset == LLAssetType::AT_LSL_TEXT)
    {
        createScript(asker, prim, name, text);
    }
    else
    {
        createNotecard(asker, prim, name, text);
    }
}

void doScriptState(const Asker& asker, const LLSD& request, bool reset)
{
    LLViewerObject* prim = ownedPrim(asker, request);
    if (!prim)
    {
        return;
    }
    LLViewerInventoryItem* item = findItem(prim, request["item"].asUUID());
    if (!item || item->getType() != LLAssetType::AT_LSL_TEXT)
    {
        fail(asker, "no such script in that prim");
        return;
    }
    LLMessageSystem* msg = gMessageSystem;
    msg->newMessageFast(reset ? _PREHASH_ScriptReset : _PREHASH_SetScriptRunning);
    msg->nextBlockFast(_PREHASH_AgentData);
    msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
    msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
    msg->nextBlockFast(_PREHASH_Script);
    msg->addUUIDFast(_PREHASH_ObjectID, prim->getID());
    msg->addUUIDFast(_PREHASH_ItemID, item->getUUID());
    if (!reset)
    {
        msg->addBOOLFast(_PREHASH_Running, request["running"].asBoolean());
    }
    msg->sendReliable(prim->getRegion()->getHost());
    answer(asker, LLSD::emptyMap());
}

void doEvents(const Asker& asker, const LLSD& request)
{
    const S64 since = request.has("since") ? request["since"].asInteger() : 0;
    const F32 wait = llclamp((F32)request["wait"].asReal(), 0.f, 60.f);
    auto collect = [since]()
    {
        LLSD list = LLSD::emptyArray();
        for (const LLSD& event : sEvents)
        {
            if (event["seq"].asInteger() > since)
            {
                list.append(event);
            }
        }
        return list;
    };
    waitFor(wait,
            [since]() { return !sEvents.empty() && sEvents.back()["seq"].asInteger() > since; },
            [asker, collect](bool)
            {
                LLSD reply;
                reply["events"] = collect();
                reply["next"] = (LLSD::Integer)(sNextEvent - 1);
                answer(asker, reply);
            });
}

void doSay(const Asker& asker, const LLSD& request)
{
    const S32 channel = request["channel"].asInteger();
    if (channel == 0)
    {
        // Channel 0 is everybody nearby; a tool should not be talking there for you.
        fail(asker, "not on channel 0: that is open chat, heard by everyone nearby");
        return;
    }
    std::string text = request["text"].asString();
    if (text.size() > 1023)
    {
        fail(asker, "too long for one chat line (1023 bytes)");
        return;
    }
    LLMessageSystem* msg = gMessageSystem;
    msg->newMessageFast(_PREHASH_ChatFromViewer);
    msg->nextBlockFast(_PREHASH_AgentData);
    msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
    msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
    msg->nextBlockFast(_PREHASH_ChatData);
    msg->addStringFast(_PREHASH_Message, text);
    msg->addU8Fast(_PREHASH_Type, CHAT_TYPE_NORMAL);
    msg->addS32("Channel", channel);
    gAgent.sendReliableMessage();
    answer(asker, LLSD::emptyMap());
}

void doTouch(const Asker& asker, const LLSD& request)
{
    LLViewerObject* prim = ownedPrim(asker, request);
    if (!prim)
    {
        return;
    }
    LLPickInfo pick;
    pick.mObjectFace = request.has("face") ? request["face"].asInteger() : -1;
    send_ObjectGrab_message(prim, pick, LLVector3::zero);
    send_ObjectDeGrab_message(prim, pick);
    answer(asker, LLSD::emptyMap());
}

void doDialogReply(const Asker& asker, const LLSD& request)
{
    std::string why;
    LLViewerObject* object = ownedObject(request["object"].asUUID(), why);
    if (!object)
    {
        fail(asker, why);
        return;
    }
    LLMessageSystem* msg = gMessageSystem;
    msg->newMessageFast(_PREHASH_ScriptDialogReply);
    msg->nextBlockFast(_PREHASH_AgentData);
    msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
    msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
    msg->nextBlockFast(_PREHASH_Data);
    msg->addUUIDFast(_PREHASH_ObjectID, object->getID());
    msg->addS32Fast(_PREHASH_ChatChannel, request["channel"].asInteger());
    msg->addS32Fast(_PREHASH_ButtonIndex, request["index"].asInteger());
    msg->addStringFast(_PREHASH_ButtonLabel, request["label"].asString());
    msg->sendReliable(object->getRegion()->getHost());
    answer(asker, LLSD::emptyMap());
}

// For trying things out: a plain box in front of you, named.
void doRez(const Asker& asker, const LLSD& request)
{
    LLViewerRegion* region = gAgent.getRegion();
    if (!region)
    {
        fail(asker, "not in a region");
        return;
    }
    LLVector3 at = gAgent.getAtAxis();
    at.mV[VZ] = 0.f;
    at.normVec();
    const LLVector3 place = gAgent.getPositionAgent() + at * 1.5f;
    std::vector<LLPointer<LLViewerObject>> before_list;
    ownedRoots(before_list);
    auto before = std::make_shared<std::set<LLUUID>>();
    for (const LLPointer<LLViewerObject>& object : before_list)
    {
        before->insert(object->getID());
    }

    LLMessageSystem* msg = gMessageSystem;
    msg->newMessageFast(_PREHASH_ObjectAdd);
    msg->nextBlockFast(_PREHASH_AgentData);
    msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
    msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
    msg->addUUIDFast(_PREHASH_GroupID, FSCommon::getGroupForRezzing());
    msg->nextBlockFast(_PREHASH_ObjectData);
    msg->addU8Fast(_PREHASH_PCode, LL_PCODE_VOLUME);
    msg->addU8Fast(_PREHASH_Material, LL_MCODE_WOOD);
    msg->addU32Fast(_PREHASH_AddFlags, 0);
    LLVolumeParams volume;
    volume.setType(LL_PCODE_PROFILE_SQUARE, LL_PCODE_PATH_LINE);
    volume.setBeginAndEndS(0.f, 1.f);
    volume.setBeginAndEndT(0.f, 1.f);
    volume.setRatio(1.f, 1.f);
    volume.setShear(0.f, 0.f);
    LLVolumeMessage::packVolumeParams(&volume, msg);
    msg->addVector3Fast(_PREHASH_Scale, LLVector3(0.5f, 0.5f, 0.5f));
    msg->addQuatFast(_PREHASH_Rotation, LLQuaternion());
    msg->addVector3Fast(_PREHASH_RayStart, place);
    msg->addVector3Fast(_PREHASH_RayEnd, place);
    msg->addU8Fast(_PREHASH_BypassRaycast, (U8)1);
    msg->addU8Fast(_PREHASH_RayEndIsIntersection, (U8)0);
    msg->addU8Fast(_PREHASH_State, 0);
    msg->addUUIDFast(_PREHASH_RayTargetID, LLUUID::null);
    msg->sendReliable(region->getHost());

    auto made = std::make_shared<LLPointer<LLViewerObject>>();
    const std::string name = request["name"].asString();
    waitFor(10.f,
            [before, made, place]()
            {
                std::vector<LLPointer<LLViewerObject>> roots;
                ownedRoots(roots);
                for (const LLPointer<LLViewerObject>& object : roots)
                {
                    if (!before->count(object->getID()) && !object->isAttachment()
                        && dist_vec(object->getPositionAgent(), place) < 2.f)
                    {
                        *made = object;
                        return true;
                    }
                }
                return false;
            },
            [asker, made, name](bool late)
            {
                if (made->isNull())
                {
                    fail(asker, "nothing appeared: building may not be allowed here");
                    return;
                }
                LLViewerObject* object = *made;
                if (!name.empty())
                {
                    LLMessageSystem* msg = gMessageSystem;
                    msg->newMessageFast(_PREHASH_ObjectName);
                    msg->nextBlockFast(_PREHASH_AgentData);
                    msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
                    msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
                    msg->nextBlockFast(_PREHASH_ObjectData);
                    msg->addU32Fast(_PREHASH_LocalID, object->getLocalID());
                    msg->addStringFast(_PREHASH_Name, name);
                    msg->sendReliable(object->getRegion()->getHost());
                    sNames[object->getID()] = { name, now() };
                }
                LLSD reply;
                reply["object"] = object->getID();
                answer(asker, reply);
            });
}

S32 attachmentPoint(const LLSD& point)
{
    if (!isAgentAvatarValid())
    {
        return -1;
    }
    if (point.isInteger())
    {
        return point.asInteger();
    }
    std::string wanted = point.asString();
    LLStringUtil::toLower(wanted);
    for (const auto& entry : gAgentAvatarp->mAttachmentPoints)
    {
        std::string name = entry.second ? entry.second->getName() : std::string();
        LLStringUtil::toLower(name);
        // A HUD point as the menus show it, too: "HUD Center 2" for "Center 2".
        if (name == wanted || (entry.second && entry.second->getIsHUDAttachment() && "hud " + name == wanted))
        {
            return entry.first;
        }
    }
    return -1;
}

void doAttach(const Asker& asker, const LLSD& request)
{
    std::string why;
    LLViewerObject* object = ownedObject(request["object"].asUUID(), why);
    if (!object)
    {
        fail(asker, why);
        return;
    }
    object = object->getRootEdit();
    if (object->isAttachment())
    {
        fail(asker, "already worn");
        return;
    }
    const S32 point = attachmentPoint(request["point"]);
    if (point <= 0)
    {
        fail(asker, "no attachment point '" + request["point"].asString() + "' (e.g. \"HUD Center\")");
        return;
    }
    // What is already worn there. Worn from the ground an object may keep its id or be given a
    // new one, so the wait is for whatever is newly worn at that point.
    std::vector<LLPointer<LLViewerObject>> before_list;
    ownedRoots(before_list);
    auto before = std::make_shared<std::set<LLUUID>>();
    for (const LLPointer<LLViewerObject>& o : before_list)
    {
        if (o->isAttachment())
        {
            before->insert(o->getID());
        }
    }
    LLMessageSystem* msg = gMessageSystem;
    msg->newMessageFast(_PREHASH_ObjectAttach);
    msg->nextBlockFast(_PREHASH_AgentData);
    msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
    msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
    msg->addU8Fast(_PREHASH_AttachmentPoint, (U8)point | ATTACHMENT_ADD);
    msg->nextBlockFast(_PREHASH_ObjectData);
    msg->addU32Fast(_PREHASH_ObjectLocalID, object->getLocalID());
    msg->addQuatFast(_PREHASH_Rotation, LLQuaternion());
    msg->sendReliable(object->getRegion()->getHost());

    // Worn, it comes back as a new object.
    auto worn = std::make_shared<LLPointer<LLViewerObject>>();
    waitFor(15.f,
            [before, worn, point]()
            {
                std::vector<LLPointer<LLViewerObject>> roots;
                ownedRoots(roots);
                for (const LLPointer<LLViewerObject>& o : roots)
                {
                    S32 at = -1;
                    if (!before->count(o->getID()) && o->isAttachment())
                    {
                        attachmentPointName(o, &at);
                        if (at == point)
                        {
                            *worn = o;
                            return true;
                        }
                    }
                }
                return false;
            },
            [asker, worn](bool)
            {
                if (worn->isNull())
                {
                    fail(asker, "it was not worn in time");
                    return;
                }
                LLSD reply;
                reply["object"] = (*worn)->getID();
                answer(asker, reply);
            });
}

void doRemove(const Asker& asker, const LLSD& request, bool take)
{
    std::string why;
    LLViewerObject* object = ownedObject(request["object"].asUUID(), why);
    if (!object)
    {
        fail(asker, why);
        return;
    }
    object = object->getRootEdit();
    LLMessageSystem* msg = gMessageSystem;
    if (object->isAttachment())
    {
        // Taking off a worn object puts it back in your inventory.
        msg->newMessageFast(_PREHASH_ObjectDetach);
        msg->nextBlockFast(_PREHASH_AgentData);
        msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
        msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
        msg->nextBlockFast(_PREHASH_ObjectData);
        msg->addU32Fast(_PREHASH_ObjectLocalID, object->getLocalID());
        msg->sendReliable(object->getRegion()->getHost());
    }
    else if (take)
    {
        LLTransactionID tid;
        tid.generate();
        msg->newMessageFast(_PREHASH_DeRezObject);
        msg->nextBlockFast(_PREHASH_AgentData);
        msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
        msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
        msg->nextBlockFast(_PREHASH_AgentBlock);
        msg->addUUIDFast(_PREHASH_GroupID, gAgent.getGroupID());
        msg->addU8Fast(_PREHASH_Destination, (U8)DRD_TAKE_INTO_AGENT_INVENTORY);
        msg->addUUIDFast(_PREHASH_DestinationID, gInventory.findCategoryUUIDForType(LLFolderType::FT_OBJECT));
        msg->addUUIDFast(_PREHASH_TransactionID, tid);
        msg->addU8Fast(_PREHASH_PacketCount, 1);
        msg->addU8Fast(_PREHASH_PacketNumber, 0);
        msg->nextBlockFast(_PREHASH_ObjectData);
        msg->addU32Fast(_PREHASH_ObjectLocalID, object->getLocalID());
        msg->sendReliable(object->getRegion()->getHost());
    }
    else
    {
        fail(asker, "not worn");
        return;
    }
    const LLUUID id = object->getID();
    waitFor(15.f,
            [id]()
            {
                LLViewerObject* o = gObjectList.findObject(id);
                return !o || o->isDead();
            },
            [asker](bool late)
            {
                if (late)
                {
                    fail(asker, "it is still there");
                    return;
                }
                answer(asker, LLSD::emptyMap());
            });
}

// For seeing what the stereo UI layers hold: the next frame's, as PNG files on this machine.
void doDumpUI(const Asker& asker, const LLSD& request)
{
    if (!SpatiandStereo::isStereo())
    {
        fail(asker, "only in the room: a window has no layers");
        return;
    }
    std::string dir = request.has("dir") ? request["dir"].asString() : std::string("/tmp/spatiworld-layers");
    LLFile::mkdir(dir);
    SpatiandStereo::dumpLayers(dir);
    waitFor(5.f, []() { return !SpatiandStereo::dumpingLayers(); },
            [asker, dir](bool late)
            {
                if (late)
                {
                    fail(asker, "no frame drew the layers");
                    return;
                }
                LLSD reply;
                reply["dir"] = dir;
                answer(asker, reply);
            });
}

// For trying out linksets: link your objects, the first one the root.
void doLink(const Asker& asker, const LLSD& request)
{
    std::vector<LLPointer<LLViewerObject>> objects;
    for (const LLSD& id : llsd::inArray(request["objects"]))
    {
        std::string why;
        LLViewerObject* object = ownedObject(id.asUUID(), why);
        if (!object)
        {
            fail(asker, why);
            return;
        }
        if (object->isAttachment())
        {
            fail(asker, "worn objects cannot be linked");
            return;
        }
        objects.push_back(object->getRootEdit());
    }
    if (objects.size() < 2)
    {
        fail(asker, "give at least two objects, the root first");
        return;
    }
    LLMessageSystem* msg = gMessageSystem;
    msg->newMessageFast(_PREHASH_ObjectLink);
    msg->nextBlockFast(_PREHASH_AgentData);
    msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
    msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
    for (const LLPointer<LLViewerObject>& object : objects)
    {
        msg->nextBlockFast(_PREHASH_ObjectData);
        msg->addU32Fast(_PREHASH_ObjectLocalID, object->getLocalID());
    }
    msg->sendReliable(objects[0]->getRegion()->getHost());
    const LLUUID root = objects[0]->getID();
    const size_t count = objects.size();
    waitFor(10.f,
            [root, count]()
            {
                LLViewerObject* o = gObjectList.findObject(root);
                if (!o || o->isDead())
                {
                    return false;
                }
                std::vector<LLPointer<LLViewerObject>> prims;
                linkset(o, prims);
                return prims.size() >= count;
            },
            [asker, root](bool late)
            {
                if (late)
                {
                    fail(asker, "they were not linked (too far apart, or not modifiable?)");
                    return;
                }
                LLSD reply;
                reply["object"] = root;
                answer(asker, reply);
            });
}

// And naming a prim, which a new box or a child of a linkset needs.
void doName(const Asker& asker, const LLSD& request)
{
    LLViewerObject* prim = ownedPrim(asker, request);
    if (!prim)
    {
        return;
    }
    const std::string name = request["name"].asString();
    LLMessageSystem* msg = gMessageSystem;
    msg->newMessageFast(_PREHASH_ObjectName);
    msg->nextBlockFast(_PREHASH_AgentData);
    msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
    msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
    msg->nextBlockFast(_PREHASH_ObjectData);
    msg->addU32Fast(_PREHASH_LocalID, prim->getLocalID());
    msg->addStringFast(_PREHASH_Name, name);
    msg->sendReliable(prim->getRegion()->getHost());
    sNames[prim->getID()] = { name, now() };
    answer(asker, LLSD::emptyMap());
}

// For finding out what a click at a place on the UI reaches: the object the viewer's own hit test
// finds there, HUD or world. Raw canvas pixels from the bottom left, as in a dump_ui picture.
void doPick(const Asker& asker, const LLSD& request)
{
    const LLVector2 scale = gViewerWindow->getDisplayScale();
    const S32 x = ll_round((F32)request["x"].asReal() / scale.mV[VX]);
    const S32 y = ll_round((F32)request["y"].asReal() / scale.mV[VY]);
    S32 face = -1;
    LLViewerObject* hit = gViewerWindow->cursorIntersect(x, y, 512.f, nullptr, -1, true, false, true, false, &face);
    LLSD reply;
    LLSD ui = LLSD::emptyArray();
    ui.append(x);
    ui.append(y);
    reply["ui"] = ui;
    reply["hud_point"] = triple(gViewerWindow->mousePointHUD(x, y));
    LLRect box;
    if (SpatiandStereo::hudBox(box))
    {
        reply["hud_box"] = llsd::array(box.mLeft, box.mBottom, box.mRight, box.mTop);
    }
    if (hit)
    {
        LLViewerObject* root = hit->getRootEdit();
        reply["object"] = root->getID();
        reply["prim"] = hit->getID();
        reply["name"] = nameOf(root);
        reply["hud"] = hit->isHUDAttachment();
        reply["face"] = face;
    }
    answer(asker, reply);
}

// And clicking there, through the viewer's own mouse handling: what a click from spatiand does
// once the window has turned it into canvas coordinates. Raw canvas pixels.
void doUIClick(const Asker& asker, const LLSD& request)
{
    const LLCoordGL pos(ll_round((F32)request["x"].asReal()), ll_round((F32)request["y"].asReal()));
    LLWindow* window = gViewerWindow->getWindow();
    gViewerWindow->handleMouseMove(window, pos, MASK_NONE);
    gViewerWindow->handleMouseDown(window, pos, MASK_NONE);
    // Let go a moment later, as a hand would.
    waitFor(0.15f, []() { return false; },
            [asker, pos](bool)
            {
                gViewerWindow->handleMouseUp(gViewerWindow->getWindow(), pos, MASK_NONE);
                // What the tool made of it.
                LLSD reply;
                if (LLTool* tool = LLToolMgr::getInstance()->getCurrentTool())
                {
                    reply["tool"] = tool->getName();
                }
                if (LLViewerObject* picked = LLToolPie::getInstance()->getPick().getObject())
                {
                    reply["picked"] = picked->getID();
                    reply["picked_hud"] = picked->isHUDAttachment();
                }
                answer(asker, reply);
            });
}

// Editing one of your own objects, as Edit in its menu does: selected, the build floater open on
// the move tool, or "tool": "rotate" or "stretch". "off" closes the build floater, which lets go
// of the selection.
void doEdit(const Asker& asker, const LLSD& request)
{
    if (request["off"].asBoolean())
    {
        LLFloaterReg::hideInstance("build");
        LLSelectMgr::getInstance()->deselectAll();
        answer(asker, LLSD::emptyMap());
        return;
    }
    LLViewerObject* prim = ownedPrim(asker, request);
    if (!prim)
    {
        return;
    }
    LLSelectMgr::getInstance()->deselectAll();
    LLSelectMgr::getInstance()->selectObjectAndFamily(prim->getRootEdit());
    handle_object_edit();
    const std::string tool = request["tool"].asString();
    if (gFloaterTools && tool == "rotate")
    {
        gFloaterTools->setEditTool(LLToolCompRotate::getInstance());
    }
    else if (gFloaterTools && tool == "stretch")
    {
        gFloaterTools->setEditTool(LLToolCompScale::getInstance());
    }
    LLSD reply;
    reply["hud"] = LLSelectMgr::getInstance()->getSelection()->getSelectType() == SELECT_TYPE_HUD;
    // Where its middle is on the canvas, in raw pixels from the bottom left as pick and ui_click
    // take them: for aiming at its edit handles.
    LLViewerObject* root = prim->getRootEdit();
    const LLVector3 middle = root->getPositionAgent();
    const LLVector2 scale = gViewerWindow->getDisplayScale();
    LLRect box;
    if (root->isHUDAttachment() && SpatiandStereo::hudBox(box))
    {
        // mousePointHUD, the other way.
        const F32 aspect = LLViewerCamera::getInstance()->getAspect();
        const F32 zoom = gAgentCamera.mHUDCurZoom;
        const F32 x = box.getCenterX() - middle.mV[VY] * zoom * box.getWidth() / aspect;
        const F32 y = box.getCenterY() + middle.mV[VZ] * zoom * box.getHeight();
        reply["middle"] = llsd::array(x * scale.mV[VX], y * scale.mV[VY]);
    }
    else
    {
        LLCoordGL at;
        if (LLViewerCamera::getInstance()->projectPosAgentToScreen(middle, at, false))
        {
            reply["middle"] = llsd::array(at.mX * scale.mV[VX], at.mY * scale.mV[VY]);
        }
    }
    answer(asker, reply);
}

// And dragging, as a hand on the pointer would: over the start a moment (for the tool there to
// light up what it would take hold of), down, across in steps, up. Raw canvas pixels. Says
// where the selection's first root was before and after, its size and its rotation.
void doUIDrag(const Asker& asker, const LLSD& request)
{
    const LLCoordGL from(ll_round((F32)request["x"].asReal()), ll_round((F32)request["y"].asReal()));
    const LLCoordGL to(ll_round((F32)request["to_x"].asReal()), ll_round((F32)request["to_y"].asReal()));
    const S32 steps = llclamp(request.has("steps") ? request["steps"].asInteger() : 10, 1, 100);
    auto where = []()
    {
        LLViewerObject* root = LLSelectMgr::getInstance()->getSelection()->getFirstRootObject(true);
        if (!root)
        {
            return LLSD();
        }
        LLSD at;
        at["position"] = triple(root->getPosition());
        at["size"] = triple(root->getScale());
        F32 roll, pitch, yaw;
        root->getRotation().getEulerAngles(&roll, &pitch, &yaw);
        at["rotation"] = triple(LLVector3(roll, pitch, yaw) * RAD_TO_DEG);
        return at;
    };
    auto reply = std::make_shared<LLSD>();
    (*reply)["before"] = where();
    gViewerWindow->handleMouseMove(gViewerWindow->getWindow(), from, MASK_NONE);
    auto step = std::make_shared<std::function<void(S32)>>();
    *step = [asker, from, to, steps, where, reply, step](S32 i)
    {
        LLWindow* window = gViewerWindow->getWindow();
        if (i == 0)
        {
            gViewerWindow->handleMouseDown(window, from, MASK_NONE);
        }
        if (i < steps)
        {
            const LLCoordGL at(from.mX + (to.mX - from.mX) * (i + 1) / steps, from.mY + (to.mY - from.mY) * (i + 1) / steps);
            gViewerWindow->handleMouseMove(window, at, MASK_NONE);
            waitFor(0.05f, []() { return false; }, [step, i](bool) { (*step)(i + 1); });
            return;
        }
        gViewerWindow->handleMouseUp(window, to, MASK_NONE);
        // The move goes to the region and comes back; a moment for it.
        waitFor(1.f, []() { return false; },
                [asker, where, reply, step](bool)
                {
                    (*reply)["after"] = where();
                    *step = nullptr;
                    answer(asker, *reply);
                });
    };
    waitFor(0.3f, []() { return false; }, [step](bool) { (*step)(0); });
}

// Laying out prims of your own objects, a HUD's buttons say: where a prim sits (relative to its
// root, or to the attachment point for a worn root) and its size, as the edit tool sets them.
void doPlace(const Asker& asker, const LLSD& request)
{
    LLViewerObject* prim = ownedPrim(asker, request);
    if (!prim)
    {
        return;
    }
    auto vec = [](const LLSD& v) { return LLVector3((F32)v[0].asReal(), (F32)v[1].asReal(), (F32)v[2].asReal()); };
    U8 type = 0;
    U8 data[64];
    S32 offset = 0;
    if (request.has("position"))
    {
        const LLVector3 position = vec(request["position"]);
        type |= UPD_POSITION;
        htolememcpy(&data[offset], position.mV, MVT_LLVector3, 12);
        offset += 12;
    }
    if (request.has("scale"))
    {
        const LLVector3 scale = vec(request["scale"]);
        type |= UPD_SCALE;
        htolememcpy(&data[offset], scale.mV, MVT_LLVector3, 12);
        offset += 12;
    }
    if (!type)
    {
        fail(asker, "give a position, a scale, or both");
        return;
    }
    LLMessageSystem* msg = gMessageSystem;
    msg->newMessageFast(_PREHASH_MultipleObjectUpdate);
    msg->nextBlockFast(_PREHASH_AgentData);
    msg->addUUIDFast(_PREHASH_AgentID, gAgent.getID());
    msg->addUUIDFast(_PREHASH_SessionID, gAgent.getSessionID());
    msg->nextBlockFast(_PREHASH_ObjectData);
    msg->addU32Fast(_PREHASH_ObjectLocalID, prim->getLocalID());
    msg->addU8Fast(_PREHASH_Type, type);
    msg->addBinaryDataFast(_PREHASH_Data, data, offset);
    msg->sendReliable(prim->getRegion()->getHost());
    answer(asker, LLSD::emptyMap());
}

void doRoom(const Asker& asker, const LLSD& request)
{
    // For comparing what the room draws with what a window draws, in the same session.
    SpatiandStereo::setRoom(request["on"].asBoolean());
    answer(asker, LLSD::emptyMap());
}

//-------------------------------------------------------------------------------------------------
// For making things: a picture of the world, a mesh or an animation tried from a file on this
// computer (seen by you alone, costing nothing), and the viewer's own upload window.

// A picture of the world as a PNG. "eye" and "look" place the camera for this one picture, in
// metres from your avatar's middle: forward, left, up; "fov" is how much it takes in from top to
// bottom, in degrees (60 with "eye": the glasses' own view is narrow). Without them it is your
// own view.
void doSnapshot(const Asker& asker, const LLSD& request)
{
    const std::string path = request.has("path") ? request["path"].asString() : std::string("/tmp/spatiworld-snapshot.png");
    const S32 width = llclamp(request.has("width") ? (S32)request["width"].asInteger() : 1024, 64, 4096);
    const S32 height = llclamp(request.has("height") ? (S32)request["height"].asInteger() : 1024, 64, 4096);

    LLViewerCamera* camera = LLViewerCamera::getInstance();
    const LLCoordFrame was = *camera;
    const F32 was_aspect = camera->getAspect();
    const F32 was_view = camera->getView();
    if (request.has("fov") || request.has("eye"))
    {
        const F32 fov = request.has("fov") ? (F32)request["fov"].asReal() : 60.f;
        camera->setViewNoBroadcast(llclamp(fov, 5.f, 120.f) * DEG_TO_RAD);
    }
    if (request.has("eye"))
    {
        LLVector3 forward = gAgent.getAtAxis();
        forward.mV[VZ] = 0.f;
        forward.normalize();
        const LLVector3 left = LLVector3::z_axis % forward;
        const LLVector3 middle = gAgentAvatarp->getPositionAgent();
        auto place = [&](const LLSD& v)
        {
            return middle + forward * (F32)v[0].asReal() + left * (F32)v[1].asReal()
                   + LLVector3::z_axis * (F32)v[2].asReal();
        };
        const LLVector3 eye = place(request["eye"]);
        const LLVector3 look = request.has("look") ? place(request["look"]) : middle;
        camera->setOriginAndLookAt(eye, LLVector3::z_axis, look);
    }

    LLPointer<LLImageRaw> raw = new LLImageRaw;
    bool taken = false;
    const bool ui = request["ui"].asBoolean();
    const bool hud = !request.has("hud") || request["hud"].asBoolean();
    if (SpatiandStereo::isStereo())
    {
        // The room's two eyes and its canvas are no picture: this one frame is drawn as a
        // window's, at the origin as the eyes are (see SpatiandStereo::beginFrame), without the
        // panels, which belong to the canvas.
        const LLRect box = gViewerWindow->getWorldViewRectRaw();
        gViewerWindow->setWorldViewRectRawForDrawing(LLRect(0, box.getHeight(), box.getWidth(), 0));
        {
            SpatiandStereo::OneView one_view;
            taken = gViewerWindow->rawSnapshot(raw, width, height, false, false, false, hud, true);
        }
        gViewerWindow->setWorldViewRectRawForDrawing(box);
    }
    else
    {
        taken = gViewerWindow->rawSnapshot(raw, width, height, false, false, ui, hud, true);
    }
    camera->setOrigin(was.getOrigin());
    camera->setAxes(was.getAtAxis(), was.getLeftAxis(), was.getUpAxis());
    camera->setAspect(was_aspect);
    camera->setViewNoBroadcast(was_view);
    if (!taken || raw->isBufferInvalid())
    {
        fail(asker, "no picture was taken");
        return;
    }
    if (raw->getWidth() != width || raw->getHeight() != height)
    {
        raw->scale(width, height);
    }
    LLPointer<LLImagePNG> png = new LLImagePNG;
    if (!png->encode(raw, 0.f) || !png->save(path))
    {
        fail(asker, "could not write " + path);
        return;
    }
    LLSD reply;
    reply["path"] = path;
    reply["width"] = raw->getWidth();
    reply["height"] = raw->getHeight();
    answer(asker, reply);
}

bool localMeshFile(const std::string& file, LLLocalMeshFile::LLLocalMeshFileInfo& info)
{
    // Local Mesh knows a file by its name without the folder or the ending.
    const std::string name = gDirUtilp->getBaseFileName(file, true);
    for (const auto& each : LLLocalMeshSystem::getInstance()->getFileInfoVector())
    {
        if (each.mName == name)
        {
            info = each;
            return true;
        }
    }
    return false;
}

// A mesh file (.dae, .gltf, .glb) shown on one of your prims, as Local Mesh does: only you see
// it, nothing is uploaded. A prim that is no mesh yet is made one for you alone first. "index"
// picks among the file's objects; "off" gives the prim back its own shape.
//-------------------------------------------------------------------------------------------------
// Fitting: a garment tried as a local mesh, measured against the body it is worn on, here in the
// viewer, where the body is. What goes out is about the garment alone -- its own points, how far
// each is from the skin, and how each would have to move to clear it. The body's mesh is used and
// forgotten: none of its points, faces or normals are ever put in an answer or a file.

struct FitTriangle
{
    LLVector3 a, b, c, n;
    S32 owner;
    S32 v[3] = { -1, -1, -1 };  // its corners in the call's table of the body's weights; -1: none (classic)
};

// One body vertex's weights: (joint, weight) pairs, the joint an index into the call's own joint names.
typedef std::vector<std::pair<S32, F32>> FitWeights;

struct FitPoint
{
    LLVector3 posed;        // where it is now, on the posed avatar
    LLVector3 bind;         // where it is in the file's own space
    F32 inv[9];             // posed-space step -> file-space step
};

// The points of a rigged volume as the avatar now holds them, as LLRiggedVolume::update makes them.
// "weights": each point's own weights as well, decoded as LLSkinningUtil::getPerVertexSkinMatrix
// decodes them (joint = whole part, weight = the rest, normalised), joints as indices into the
// volume's skin->mJointNames.
bool fitPosed(LLVOVolume* vol, LLVOAvatar* avatar, std::vector<FitPoint>& points, std::vector<S32>* triangles,
              std::vector<FitWeights>* weights = nullptr)
{
    const LLMeshSkinInfo* skin = vol ? vol->getSkinInfo() : nullptr;
    LLVolume* volume = vol ? vol->getVolume() : nullptr;
    if (!skin || !volume || !avatar)
    {
        return false;
    }
    LLMatrix4a mat[LL_MAX_JOINTS_PER_MESH_OBJECT];
    const U32 count = LLSkinningUtil::getMeshJointCount(skin);
    LLSkinningUtil::initSkinningMatrixPalette(mat, count, skin, avatar);
    const LLMatrix4a bind_shape = skin->mBindShapeMatrix;
    const U32 max_joints = LLSkinningUtil::getMaxJointCount();
    for (S32 i = 0; i < volume->getNumVolumeFaces(); ++i)
    {
        const LLVolumeFace& face = volume->getVolumeFace(i);
        if (!face.mWeights || !face.mPositions)
        {
            continue;
        }
        // A body's face set to nothing is not skin: a mesh body keeps its alternatives (other feet,
        // hands, shapes) and the parts its wearer hides as faces of alpha 0. Counted as skin, they
        // held cloth 3 to 5 cm out from the skin that shows (2026-11-25).
        if (triangles)
        {
            const LLTextureEntry* te = vol->getTE((U8)i);
            if (te && te->getColor().mV[VALPHA] < 0.01f)
            {
                continue;
            }
        }
        const S32 first = (S32)points.size();
        for (S32 j = 0; j < face.mNumVertices; ++j)
        {
            LLMatrix4a final_mat;
            LLSkinningUtil::getPerVertexSkinMatrix(face.mWeights[j].getF32ptr(), mat, false, final_mat, max_joints);
            LLVector4a t, dst;
            bind_shape.affineTransform(face.mPositions[j], t);
            final_mat.affineTransform(t, dst);
            FitPoint point;
            point.posed.set(dst.getF32ptr());
            point.bind.set(t.getF32ptr());
            // posed = x*r0 + y*r1 + z*r2 + r3: the three rows are where the file's axes go.
            const F32* m = final_mat.getF32ptr();
            const F32 a = m[0], b = m[4], c = m[8], d = m[1], e = m[5], f = m[9], g = m[2], h = m[6], k = m[10];
            const F32 det = a * (e * k - f * h) - b * (d * k - f * g) + c * (d * h - e * g);
            const F32 s = fabsf(det) > 1e-12f ? 1.f / det : 0.f;
            point.inv[0] = (e * k - f * h) * s; point.inv[1] = (c * h - b * k) * s; point.inv[2] = (b * f - c * e) * s;
            point.inv[3] = (f * g - d * k) * s; point.inv[4] = (a * k - c * g) * s; point.inv[5] = (c * d - a * f) * s;
            point.inv[6] = (d * h - e * g) * s; point.inv[7] = (b * g - a * h) * s; point.inv[8] = (a * e - b * d) * s;
            points.push_back(point);
            if (weights)
            {
                const S32 last = (S32)llmin((U32)skin->mJointNames.size(), llmin(count, max_joints)) - 1;
                const F32* w = face.mWeights[j].getF32ptr();
                FitWeights own;
                F32 scale = 0.f;
                for (S32 k = 0; k < 4; ++k)
                {
                    const F32 part = w[k] - floorf(w[k]);
                    if (part <= 0.f || last < 0) continue;
                    const S32 joint = llclamp((S32)floorf(w[k]), 0, last);
                    bool merged = false;
                    for (auto& jw : own)
                        if (jw.first == joint) { jw.second += part; merged = true; }
                    if (!merged) own.emplace_back(joint, part);
                    scale += part;
                }
                if (scale > 0.f)
                    for (auto& jw : own) jw.second /= scale;
                weights->push_back(std::move(own));
            }
        }
        if (triangles && face.mIndices)
        {
            for (S32 j = 0; j + 2 < face.mNumIndices; j += 3)
            {
                triangles->push_back(first + face.mIndices[j]);
                triangles->push_back(first + face.mIndices[j + 1]);
                triangles->push_back(first + face.mIndices[j + 2]);
            }
        }
    }
    return !points.empty();
}

// The classic avatar's own body (head, upper, lower), posed as its shader poses it: each point with
// one joint and a share of the next, the joint's place in the world with its pivot added
// (LLViewerJointMesh::uploadJointMatrices, avatarSkinV.glsl).
S32 fitClassicBody(LLVOAvatar* avatar, std::vector<FitTriangle>& triangles, S32 owner)
{
    S32 made = 0;
    for (S32 id : { (S32)LLAvatarAppearanceDefines::MESH_ID_HEAD, (S32)LLAvatarAppearanceDefines::MESH_ID_UPPER_BODY,
                    (S32)LLAvatarAppearanceDefines::MESH_ID_LOWER_BODY })
    {
        LLViewerJoint* lods = avatar->bodyPart(id);
        if (!lods || lods->mMeshParts.empty()) continue;
        LLAvatarJointMesh* part = lods->mMeshParts[0];     // the finest
        LLPolyMesh* mesh = part ? part->getMesh() : nullptr;
        LLPolyMesh* reference = mesh ? mesh->getReferenceMesh() : nullptr;
        if (!reference || !mesh->getCoords() || !mesh->getWeights()) continue;
        const size_t joints = llmin(reference->mJointRenderData.size(), (size_t)LL_CHARACTER_MAX_JOINTS_PER_MESH);
        if (!joints) continue;
        std::vector<LLMatrix4> mat(joints);
        for (size_t j = 0; j < joints; ++j) mat[j] = *reference->mJointRenderData[j]->mWorldMatrix;
        std::vector<LLVector3> pivots;
        bool last = false;
        for (size_t j = 0; j < reference->mJointRenderData.size() && pivots.size() < joints; ++j)
        {
            LLSkinJoint* sj = reference->mJointRenderData[j]->mSkinJoint;
            if (!sj) { last = false; continue; }
            if (!last) pivots.push_back(sj->mRootToParentJointSkinOffset);
            if (pivots.size() < joints) pivots.push_back(sj->mRootToJointSkinOffset);
            last = true;
        }
        for (size_t i = 0; i < pivots.size() && i < joints; ++i)
        {
            mat[i].translate(pivots[i] * mat[i].getMat3());
        }
        const LLVector4a* coords = mesh->getCoords();
        const F32* weights = mesh->getWeights();
        const U32 count = mesh->getNumVertices();
        std::vector<LLVector3> posed(count);
        for (U32 k = 0; k < count; ++k)
        {
            const S32 i = llclamp((S32)floorf(weights[k]), 0, (S32)joints - 1);
            const S32 next = llmin(i + 1, (S32)joints - 1);
            const F32 share = weights[k] - floorf(weights[k]);
            const LLVector3 v(coords[k].getF32ptr());
            posed[k] = (v * mat[i]) * (1.f - share) + (v * mat[next]) * share;
        }
        LLPolyFace* faces = mesh->getFaces();
        for (S32 f = 0; f < mesh->getNumFaces(); ++f)
        {
            FitTriangle t;
            t.a = posed[faces[f][0]]; t.b = posed[faces[f][1]]; t.c = posed[faces[f][2]];
            t.n = (t.b - t.a) % (t.c - t.a);
            if (t.n.normalize() < 1e-9f) continue;
            t.owner = owner;
            triangles.push_back(t);
            ++made;
        }
    }
    return made;
}

LLVector3 fitNearestOnTriangle(const LLVector3& p, const FitTriangle& t)
{
    const LLVector3 ab = t.b - t.a, ac = t.c - t.a, ap = p - t.a;
    const F32 d1 = ab * ap, d2 = ac * ap;
    if (d1 <= 0.f && d2 <= 0.f) return t.a;
    const LLVector3 bp = p - t.b;
    const F32 d3 = ab * bp, d4 = ac * bp;
    if (d3 >= 0.f && d4 <= d3) return t.b;
    const F32 vc = d1 * d4 - d3 * d2;
    if (vc <= 0.f && d1 >= 0.f && d3 <= 0.f) return t.a + ab * (d1 / (d1 - d3));
    const LLVector3 cp = p - t.c;
    const F32 d5 = ab * cp, d6 = ac * cp;
    if (d6 >= 0.f && d5 <= d6) return t.c;
    const F32 vb = d5 * d2 - d1 * d6;
    if (vb <= 0.f && d2 >= 0.f && d6 <= 0.f) return t.a + ac * (d2 / (d2 - d6));
    const F32 va = d3 * d6 - d5 * d4;
    if (va <= 0.f && (d4 - d3) >= 0.f && (d5 - d6) >= 0.f) return t.b + (t.c - t.b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    const F32 denom = 1.f / (va + vb + vc);
    return t.a + ab * (vb * denom) + ac * (vc * denom);
}

struct FitGrid
{
    F32 cell = 0.03f;
    std::unordered_map<U64, std::vector<S32>> cells;
    static U64 key(S32 x, S32 y, S32 z)
    {
        return ((U64)(U32)(x + 100000) << 42) ^ ((U64)(U32)(y + 100000) << 21) ^ (U64)(U32)(z + 100000);
    }
    S32 at(F32 v) const { return (S32)floorf(v / cell); }
    void add(S32 index, const LLVector3& lo, const LLVector3& hi)
    {
        for (S32 x = at(lo.mV[0]); x <= at(hi.mV[0]); ++x)
            for (S32 y = at(lo.mV[1]); y <= at(hi.mV[1]); ++y)
                for (S32 z = at(lo.mV[2]); z <= at(hi.mV[2]); ++z)
                    cells[key(x, y, z)].push_back(index);
    }
};

// The skin nearest a point: how far (below zero inside it), which way is out, and whose it is.
bool fitNearest(const LLVector3& p, const FitGrid& grid, const std::vector<FitTriangle>& triangles, F32 reach, F32& distance,
                LLVector3& out, S32& owner, S32* which = nullptr, LLVector3* where = nullptr)
{
    F32 best = reach * reach;
    bool found = false;
    const S32 span = (S32)ceilf(reach / grid.cell);
    const S32 cx = grid.at(p.mV[0]), cy = grid.at(p.mV[1]), cz = grid.at(p.mV[2]);
    for (S32 x = cx - span; x <= cx + span; ++x)
        for (S32 y = cy - span; y <= cy + span; ++y)
            for (S32 z = cz - span; z <= cz + span; ++z)
            {
                auto cell = grid.cells.find(FitGrid::key(x, y, z));
                if (cell == grid.cells.end()) continue;
                for (S32 index : cell->second)
                {
                    const FitTriangle& t = triangles[index];
                    const LLVector3 q = fitNearestOnTriangle(p, t);
                    const LLVector3 away = p - q;
                    const F32 d2 = away.lengthSquared();
                    if (d2 < best)
                    {
                        best = d2;
                        found = true;
                        const F32 d = sqrtf(d2);
                        const bool inside = (away * t.n) < 0.f;
                        distance = inside ? -d : d;
                        out = (d > 1e-5f && !inside) ? away * (1.f / d) : t.n;
                        owner = t.owner;
                        if (which) *which = index;
                        if (where) *where = q;
                    }
                }
            }
    return found;
}

// fit prim=ID [clear=0.006] [reach=0.06] [skip=[ids]] [only=[ids]] [rounds=6] [soft=0.012] [dry=true]
//     [want=FILE] [joints=[names]]   (joints: also "posed_on", each point posed as if wholly on that joint)
//     [weights=true]   (also "skin", "skin_joints", "skin_d", "skin_body": the body's weights under each
//                       garment point, mixed from its nearest skin triangle; only at the garment's points)
//     [unrigged=true]  (what is worn unrigged counts as body too, its faces where they are drawn now: hair on
//                       the skull under a raised hood; such a body has no weights. Only rigged mesh otherwise)
// "want": a file holding one number for each of the garment's points, in the order of "at" -- how far
// off the skin that point is to lie (as it did on the body the garment was made on); below zero, the
// point is only kept clear. With it cloth standing off this body is drawn in as well as cloth in the
// skin pushed out, so a garment made on one body lies on another as it was made to.
// Where each of a garment's points would be, posed now, if it went wholly with one of the garment's joints: for
// measuring how a body's physics moves (a breast's bones) against how the garment's weights follow it. Bone
// motion only; nothing of the body. Empty if the garment has no such joint.
std::vector<F32> fitPosedOnJoint(LLVOVolume* vol, LLVOAvatar* avatar, const std::string& joint)
{
    std::vector<F32> out;
    const LLMeshSkinInfo* skin = vol ? vol->getSkinInfo() : nullptr;
    LLVolume* volume = vol ? vol->getVolume() : nullptr;
    if (!skin || !volume || !avatar) return out;
    S32 j = -1;
    for (size_t k = 0; k < skin->mJointNames.size(); ++k)
        if (skin->mJointNames[k] == joint) j = (S32)k;
    const U32 count = LLSkinningUtil::getMeshJointCount(skin);
    if (j < 0 || j >= (S32)count) return out;
    LLMatrix4a mat[LL_MAX_JOINTS_PER_MESH_OBJECT];
    LLSkinningUtil::initSkinningMatrixPalette(mat, count, skin, avatar);
    const LLMatrix4a bind_shape = skin->mBindShapeMatrix;
    for (S32 i = 0; i < volume->getNumVolumeFaces(); ++i)
    {
        const LLVolumeFace& face = volume->getVolumeFace(i);
        if (!face.mWeights || !face.mPositions) continue;
        for (S32 v = 0; v < face.mNumVertices; ++v)
        {
            LLVector4a t, dst;
            bind_shape.affineTransform(face.mPositions[v], t);
            mat[j].affineTransform(t, dst);
            out.push_back(dst[0]); out.push_back(dst[1]); out.push_back(dst[2]);
        }
    }
    return out;
}

void doFit(const Asker& asker, const LLSD& request)
{
    LLPointer<LLViewerObject> prim = ownedPrim(asker, request);
    if (prim.isNull())
    {
        return;
    }
    LLVOVolume* garment = dynamic_cast<LLVOVolume*>(prim.get());
    if (!isAgentAvatarValid() || !garment || !garment->isRiggedMesh() || !garment->isAttachment())
    {
        fail(asker, "the garment has to be a rigged mesh, worn");
        return;
    }
    const F32 clear = request.has("clear") ? (F32)request["clear"].asReal() : 0.006f;
    const F32 reach = request.has("reach") ? (F32)request["reach"].asReal() : 0.06f;
    const F32 soft = request.has("soft") ? (F32)request["soft"].asReal() : 0.012f;
    const S32 rounds = request.has("rounds") ? (S32)request["rounds"].asInteger() : 6;
    std::set<LLUUID> skip, only;
    for (LLSD::array_const_iterator it = request["skip"].beginArray(); it != request["skip"].endArray(); ++it) skip.insert(it->asUUID());
    for (LLSD::array_const_iterator it = request["only"].beginArray(); it != request["only"].endArray(); ++it) only.insert(it->asUUID());

    std::vector<FitPoint> cloth;
    if (!fitPosed(garment, gAgentAvatarp, cloth, nullptr))
    {
        fail(asker, "the garment's points could not be read");
        return;
    }
    // weights=true: the body's own weights under each of the garment's points. The body's weights are
    // read here and used only to say them at the garment's points; never one of the body's own.
    const bool want_weights = request["weights"].asBoolean();
    std::vector<FitWeights> body_weights;
    std::vector<std::string> joint_names;
    std::map<std::string, S32> joint_index;

    // The body: every rigged mesh worn that is not itself being tried from a file.
    std::vector<FitTriangle> triangles;
    LLSD bodies = LLSD::emptyArray();
    std::vector<S32> nearest_count;
    for (auto& point : gAgentAvatarp->mAttachmentPoints)
    {
        LLViewerJointAttachment* attachment = point.second;
        if (!attachment || attachment->getIsHUDAttachment())
        {
            continue;
        }
        for (auto& worn : attachment->mAttachedObjects)
        {
            if (worn.isNull()) continue;
            std::vector<LLViewerObject*> parts{ worn.get() };
            for (auto& child : worn->getChildren()) parts.push_back(child.get());
            for (LLViewerObject* part : parts)
            {
                LLVOVolume* vol = dynamic_cast<LLVOVolume*>(part);
                if (!vol || vol == garment || vol->mIsLocalMesh || !vol->isRiggedMesh()) continue;
                if (skip.count(vol->getID()) || (!only.empty() && !only.count(vol->getID()))) continue;
                std::vector<FitPoint> points;
                std::vector<S32> index;
                std::vector<FitWeights> own_weights;
                if (!fitPosed(vol, gAgentAvatarp, points, &index, want_weights ? &own_weights : nullptr)) continue;
                const S32 owner = (S32)bodies.size();
                const S32 base = (S32)body_weights.size();
                if (want_weights)
                {
                    // This body's joints, by name, into the call's one list.
                    const LLMeshSkinInfo* skin = vol->getSkinInfo();
                    std::vector<S32> to_call(skin->mJointNames.size());
                    for (size_t k = 0; k < skin->mJointNames.size(); ++k)
                    {
                        const std::string& name = skin->mJointNames[k];
                        auto found = joint_index.find(name);
                        if (found == joint_index.end())
                        {
                            found = joint_index.emplace(name, (S32)joint_names.size()).first;
                            joint_names.push_back(name);
                        }
                        to_call[k] = found->second;
                    }
                    for (FitWeights& w : own_weights)
                    {
                        for (auto& jw : w) jw.first = to_call[jw.first];
                        body_weights.push_back(std::move(w));
                    }
                }
                for (size_t i = 0; i + 2 < index.size(); i += 3)
                {
                    FitTriangle t;
                    t.a = points[index[i]].posed; t.b = points[index[i + 1]].posed; t.c = points[index[i + 2]].posed;
                    t.n = (t.b - t.a) % (t.c - t.a);
                    if (t.n.normalize() < 1e-9f) continue;
                    t.owner = owner;
                    if (want_weights)
                        for (S32 k = 0; k < 3; ++k) t.v[k] = base + index[i + k];
                    triangles.push_back(t);
                }
                LLSD body;
                body["id"] = vol->getID();
                body["triangles"] = (S32)(index.size() / 3);
                body["lod"] = vol->getLOD();
                bodies.append(body);
                nearest_count.push_back(0);
            }
        }
    }
    // unrigged=true: what is worn unrigged is body too, where it is drawn now (hair made of prims on
    // the skull comes through a raised hood, if the fit looks at rigged mesh alone). Faces set to nothing
    // are left out as a mesh body's are; no weights (a corner of -1, as the classic body's).
    if (request["unrigged"].asBoolean())
    {
        for (auto& point : gAgentAvatarp->mAttachmentPoints)
        {
            LLViewerJointAttachment* attachment = point.second;
            if (!attachment || attachment->getIsHUDAttachment()) continue;
            for (auto& worn : attachment->mAttachedObjects)
            {
                if (worn.isNull()) continue;
                std::vector<LLViewerObject*> parts{ worn.get() };
                for (auto& child : worn->getChildren()) parts.push_back(child.get());
                for (LLViewerObject* part : parts)
                {
                    LLVOVolume* vol = dynamic_cast<LLVOVolume*>(part);
                    if (!vol || vol == garment || vol->mIsLocalMesh || vol->isRiggedMesh()) continue;
                    if (skip.count(vol->getID()) || (!only.empty() && !only.count(vol->getID()))) continue;
                    LLVolume* volume = vol->getVolume();
                    if (!volume) continue;
                    const S32 owner = (S32)bodies.size();
                    S32 made = 0;
                    for (S32 i = 0; i < volume->getNumVolumeFaces(); ++i)
                    {
                        const LLTextureEntry* te = vol->getTE((U8)i);
                        if (te && te->getColor().mV[VALPHA] < 0.01f) continue;
                        const LLVolumeFace& face = volume->getVolumeFace(i);
                        if (!face.mPositions || !face.mIndices) continue;
                        std::vector<LLVector3> at(face.mNumVertices);
                        for (S32 j = 0; j < face.mNumVertices; ++j)
                            at[j] = vol->volumePositionToAgent(LLVector3(face.mPositions[j].getF32ptr()));
                        for (S32 j = 0; j + 2 < face.mNumIndices; j += 3)
                        {
                            FitTriangle t;
                            t.a = at[face.mIndices[j]]; t.b = at[face.mIndices[j + 1]]; t.c = at[face.mIndices[j + 2]];
                            t.n = (t.b - t.a) % (t.c - t.a);
                            if (t.n.normalize() < 1e-9f) continue;
                            t.owner = owner;
                            triangles.push_back(t);
                            ++made;
                        }
                    }
                    if (!made) continue;
                    LLSD body;
                    body["id"] = vol->getID();
                    body["triangles"] = made;
                    body["lod"] = vol->getLOD();
                    body["unrigged"] = true;
                    bodies.append(body);
                    nearest_count.push_back(0);
                }
            }
        }
    }
    // No mesh body worn (or classic=true): the avatar's own classic body.
    if (triangles.empty() || request["classic"].asBoolean())
    {
        const S32 made = fitClassicBody(gAgentAvatarp, triangles, (S32)bodies.size());
        if (made)
        {
            LLSD body;
            body["classic"] = true;
            body["triangles"] = made;
            body["lod"] = 0;
            bodies.append(body);
            nearest_count.push_back(0);
        }
    }
    if (triangles.empty())
    {
        fail(asker, "no body to fit to");
        return;
    }
    std::vector<F32> want;
    if (request.has("want"))
    {
        llifstream in(request["want"].asString().c_str());
        F32 v;
        while (in >> v) want.push_back(v);
        if (want.size() != cloth.size())
        {
            fail(asker, llformat("want holds %d numbers, the garment has %d points", (S32)want.size(), (S32)cloth.size()));
            return;
        }
    }

    // What follows is only arithmetic on what was read above, and it can take long: a body of some
    // two hundred pieces and a dense head, looked at 10 cm round each point, held the viewer's main
    // thread for 101 s and the region dropped the avatar (2026-11-25). So it goes on a thread of its
    // own, with its own copies; the answer is sent from the main thread when it is done.
    struct FitJob
    {
        std::vector<FitPoint> cloth;
        std::vector<FitTriangle> triangles;
        std::vector<F32> want;
        std::vector<S32> nearest_count;
        LLSD bodies;
        F32 clear, reach, soft;
        S32 rounds;
        bool dry;
        LLSD reply;
        std::vector<std::pair<std::string, std::vector<F32>>> on_joint;   // joints=[...]: posed as if wholly on each
        bool weights = false;
        std::vector<FitWeights> body_weights;   // weights=true: the body's, for mixing at the garment's points
        std::vector<std::string> joint_names;
        std::atomic<bool> done{ false };
    };
    auto job = std::make_shared<FitJob>();
    job->cloth = std::move(cloth); job->triangles = std::move(triangles); job->want = std::move(want);
    job->nearest_count = std::move(nearest_count); job->bodies = llsd_clone(bodies);   // its own: LLSD counts its sharers without locks
    job->clear = clear; job->reach = reach; job->soft = soft; job->rounds = rounds; job->dry = request["dry"].asBoolean();
    job->weights = want_weights; job->body_weights = std::move(body_weights); job->joint_names = std::move(joint_names);
    for (LLSD::array_const_iterator it = request["joints"].beginArray(); it != request["joints"].endArray(); ++it)
        job->on_joint.emplace_back(it->asString(), fitPosedOnJoint(garment, gAgentAvatarp, it->asString()));
    std::thread([job]()
    {
    const std::vector<FitPoint>& cloth = job->cloth;
    const std::vector<FitTriangle>& triangles = job->triangles;
    const std::vector<F32>& want = job->want;
    std::vector<S32>& nearest_count = job->nearest_count;
    LLSD& bodies = job->bodies;
    const F32 clear = job->clear, reach = job->reach, soft = job->soft;
    const S32 rounds = job->rounds;
    FitGrid grid;
    for (S32 i = 0; i < (S32)triangles.size(); ++i)
    {
        const FitTriangle& t = triangles[i];
        LLVector3 lo = t.a, hi = t.a;
        for (const LLVector3* v : { &t.b, &t.c })
            for (S32 k = 0; k < 3; ++k) { lo.mV[k] = llmin(lo.mV[k], v->mV[k]); hi.mV[k] = llmax(hi.mV[k], v->mV[k]); }
        grid.add(i, lo, hi);
    }

    auto tally = [&](const std::vector<LLVector3>& moved, bool count_owners)
    {
        LLSD stats;
        S32 inside = 0, close = 0, near_body = 0;
        F32 least = 1.f, sum = 0.f;
        for (size_t i = 0; i < cloth.size(); ++i)
        {
            F32 d; LLVector3 out; S32 owner;
            if (!fitNearest(cloth[i].posed + moved[i], grid, triangles, reach, d, out, owner)) continue;
            ++near_body; sum += d; least = llmin(least, d);
            if (d < 0.f) ++inside;
            if (d < clear) ++close;
            if (count_owners) ++nearest_count[owner];
        }
        stats["points"] = (S32)cloth.size();
        stats["near_body"] = near_body;
        stats["inside"] = inside;
        stats["closer_than_clear"] = close;
        stats["least"] = near_body ? least : 0.f;
        stats["mean"] = near_body ? sum / near_body : 0.f;
        return stats;
    };

    std::vector<LLVector3> moved(cloth.size());
    LLSD reply;
    reply["before"] = tally(moved, true);
    for (S32 i = 0; i < (S32)bodies.size(); ++i) bodies[i]["nearest_to"] = nearest_count[i];
    reply["bodies"] = bodies;
    reply["clear"] = clear;
    reply["reach"] = reach;
    if (job->weights)
    {
        // At each garment point (where it is now, before any push): the nearest skin, and the
        // weights of that triangle's corners mixed by where on it that skin point is.
        const std::vector<FitWeights>& bw = job->body_weights;
        LLSD skin = LLSD::emptyArray(), skin_d = LLSD::emptyArray(), skin_body = LLSD::emptyArray();
        std::vector<F32> mix(job->joint_names.size());
        std::vector<bool> used(job->joint_names.size());
        for (size_t i = 0; i < cloth.size(); ++i)
        {
            F32 d = 0.f; LLVector3 out, q; S32 owner = -1, which = -1;
            if (!fitNearest(cloth[i].posed, grid, triangles, reach, d, out, owner, &which, &q))
            {
                skin.append(LLSD::emptyArray()); skin_d.append(LLSD()); skin_body.append(-1);
                continue;
            }
            skin_d.append(ll_round(d * 100000.f) / 100000.0);
            const FitTriangle& t = triangles[which];
            if (t.v[0] < 0)
            {
                skin.append(LLSD::emptyArray()); skin_body.append(-1);
                continue;
            }
            // Barycentric (q lies on the triangle, edges included).
            const LLVector3 e0 = t.b - t.a, e1 = t.c - t.a, e2 = q - t.a;
            const F32 d00 = e0 * e0, d01 = e0 * e1, d11 = e1 * e1, d20 = e2 * e0, d21 = e2 * e1;
            const F32 den = d00 * d11 - d01 * d01;
            F32 bv = 0.f, bc = 0.f;
            if (fabsf(den) > 1e-20f)
            {
                bv = (d11 * d20 - d01 * d21) / den;
                bc = (d00 * d21 - d01 * d20) / den;
            }
            bv = llclamp(bv, 0.f, 1.f); bc = llclamp(bc, 0.f, 1.f);
            const F32 ba = llmax(0.f, 1.f - bv - bc);
            const F32 bary[3] = { ba, bv, bc };
            std::vector<S32> touched;
            for (S32 k = 0; k < 3; ++k)
            {
                if (bary[k] <= 0.f || t.v[k] >= (S32)bw.size()) continue;
                for (const auto& jw : bw[t.v[k]])
                {
                    if (!used[jw.first]) { used[jw.first] = true; touched.push_back(jw.first); }
                    mix[jw.first] += bary[k] * jw.second;
                }
            }
            std::vector<std::pair<F32, S32>> sorted;
            for (S32 j : touched)
            {
                if (mix[j] > 0.f) sorted.emplace_back(mix[j], j);
                mix[j] = 0.f; used[j] = false;
            }
            std::sort(sorted.begin(), sorted.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
            if (sorted.size() > 8) sorted.resize(8);
            F32 total = 0.f;
            for (const auto& wj : sorted) total += wj.first;
            LLSD entry = LLSD::emptyArray();
            for (const auto& wj : sorted)
            {
                LLSD pair = LLSD::emptyArray();
                pair.append(wj.second);
                pair.append(ll_round(wj.first / total * 1000000.f) / 1000000.0);
                entry.append(pair);
            }
            skin.append(entry);
            skin_body.append(owner);
        }
        LLSD names = LLSD::emptyArray();
        for (const std::string& name : job->joint_names) names.append(name);
        reply["skin_joints"] = names;
        reply["skin"] = skin;
        reply["skin_d"] = skin_d;
        reply["skin_body"] = skin_body;
        if (job->dry)
        {
            LLSD at = LLSD::emptyArray();
            for (size_t i = 0; i < cloth.size(); ++i)
                for (S32 k = 0; k < 3; ++k) at.append(cloth[i].bind.mV[k]);
            reply["at"] = at;
        }
    }
    if (!job->dry)
    {
        // The cloth's own points, for spreading a push to the cloth around it (both its sides, and
        // across its seams, which a walk along its faces would not cross).
        FitGrid own;
        own.cell = llmax(soft, 0.004f);
        for (S32 i = 0; i < (S32)cloth.size(); ++i) own.add(i, cloth[i].posed, cloth[i].posed);
        for (S32 round = 0; round < rounds; ++round)
        {
            std::vector<LLVector3> push(cloth.size());
            bool any = false;
            for (size_t i = 0; i < cloth.size(); ++i)
            {
                F32 d; LLVector3 out; S32 owner;
                if (!fitNearest(cloth[i].posed + moved[i], grid, triangles, reach, d, out, owner)) continue;
                const F32 aim = (!want.empty() && want[i] >= 0.f) ? llmax(want[i], clear) : -1.f;
                if (d < clear || (aim >= 0.f && fabsf(aim - d) > 0.0003f))
                {
                    push[i] = out * ((aim >= 0.f ? aim : clear) - d);
                    any = true;
                }
            }
            if (!any) break;
            const bool last = round >= rounds - 2;     // the last rounds push only what still needs it
            for (size_t i = 0; i < cloth.size(); ++i)
            {
                if (last || soft <= 0.f) { moved[i] += push[i]; continue; }
                LLVector3 sum; F32 weight = 0.f;
                const LLVector3& p = cloth[i].posed;
                const S32 cx = own.at(p.mV[0]), cy = own.at(p.mV[1]), cz = own.at(p.mV[2]);
                for (S32 x = cx - 1; x <= cx + 1; ++x)
                    for (S32 y = cy - 1; y <= cy + 1; ++y)
                        for (S32 z = cz - 1; z <= cz + 1; ++z)
                        {
                            auto cell = own.cells.find(FitGrid::key(x, y, z));
                            if (cell == own.cells.end()) continue;
                            for (S32 other : cell->second)
                            {
                                const F32 r2 = (cloth[other].posed - p).lengthSquared();
                                if (r2 > soft * soft) continue;
                                const F32 w = 1.f - r2 / (soft * soft);
                                sum += push[other] * w; weight += w;
                            }
                        }
                LLVector3 spread = weight > 0.f ? sum * (1.f / weight) : LLVector3();
                // never less than its own need, along its own way out (cloth being drawn in goes the
                // even way, with its neighbours)
                if (want.empty() && push[i].lengthSquared() > spread.lengthSquared()) spread = push[i];
                moved[i] += spread;
            }
        }
        reply["after"] = tally(moved, false);
        // The garment's points in its file's space, and each one's step there.
        LLSD at = LLSD::emptyArray(), step = LLSD::emptyArray();
        F32 longest = 0.f;
        S32 changed = 0;
        for (size_t i = 0; i < cloth.size(); ++i)
        {
            const F32* m = cloth[i].inv;
            const LLVector3& v = moved[i];
            const LLVector3 s(m[0] * v.mV[0] + m[1] * v.mV[1] + m[2] * v.mV[2], m[3] * v.mV[0] + m[4] * v.mV[1] + m[5] * v.mV[2],
                              m[6] * v.mV[0] + m[7] * v.mV[1] + m[8] * v.mV[2]);
            for (S32 k = 0; k < 3; ++k) { at.append(cloth[i].bind.mV[k]); step.append(s.mV[k]); }
            longest = llmax(longest, s.length());
            if (s.lengthSquared() > 1e-10f) ++changed;
        }
        reply["at"] = at;
        reply["step"] = step;
        reply["moved_points"] = changed;
        reply["longest_step"] = longest;
    }
    if (!job->on_joint.empty())
    {
        LLSD posed_on = LLSD::emptyMap();
        for (const auto& pj : job->on_joint)
        {
            LLSD arr = LLSD::emptyArray();
            for (F32 f : pj.second) arr.append(f);
            posed_on[pj.first] = arr;
        }
        reply["posed_on"] = posed_on;
    }
    job->reply = reply;
    job->done = true;
    }).detach();
    waitFor(900.f, [job]() { return job->done.load(); },
            [asker, job](bool late)
            {
                if (late) fail(asker, "the fit took more than 15 minutes");
                else answer(asker, job->reply);
            });
}


// probe prim=GARMENT object=OBJECT: where something else worn hangs to, in the garment's own file space
// -- the lowest point of OBJECT's shown faces (a chain's end), carried into the file by the garment
// point nearest it. Only that one point comes out, never the object's shape.
void doProbe(const Asker& asker, const LLSD& request)
{
    LLPointer<LLViewerObject> prim = ownedPrim(asker, request);
    if (prim.isNull()) return;
    LLVOVolume* garment = dynamic_cast<LLVOVolume*>(prim.get());
    if (!isAgentAvatarValid() || !garment || !garment->isRiggedMesh())
    {
        fail(asker, "the garment has to be a rigged mesh, worn");
        return;
    }
    const LLUUID target = request["object"].asUUID();
    LLViewerObject* root = nullptr;
    for (auto& point : gAgentAvatarp->mAttachmentPoints)
        for (auto& worn : point.second->mAttachedObjects)
            if (worn.notNull() && worn->getID() == target) root = worn.get();
    if (!root)
    {
        fail(asker, "that object is not worn");
        return;
    }
    std::vector<LLViewerObject*> parts{ root };
    for (auto& child : root->getChildren()) parts.push_back(child.get());
    bool found = false;
    LLVector3 low;
    S32 seen = 0, hidden = 0;
    for (LLViewerObject* part : parts)
    {
        LLVOVolume* vol = dynamic_cast<LLVOVolume*>(part);
        if (!vol || !vol->getVolume()) continue;
        ++seen;
        std::vector<FitPoint> rigged;
        const bool is_rigged = vol->isRiggedMesh() && fitPosed(vol, gAgentAvatarp, rigged, nullptr);
        LLVolume* volume = vol->getVolume();
        S32 base = 0;
        for (S32 i = 0; i < volume->getNumVolumeFaces(); ++i)
        {
            const LLVolumeFace& face = volume->getVolumeFace(i);
            const LLTextureEntry* te = vol->getTE((U8)i);
            const bool shown = !(te && te->getColor().mV[VALPHA] < 0.01f);
            if (!shown) ++hidden;
            for (S32 j = 0; j < face.mNumVertices; ++j)
            {
                LLVector3 p;
                if (is_rigged)
                {
                    if (base + j >= (S32)rigged.size()) break;
                    p = rigged[base + j].posed;
                }
                else
                {
                    p = vol->volumePositionToAgent(LLVector3(face.mPositions[j].getF32ptr()));
                }
                if (shown && (!found || p.mV[VZ] < low.mV[VZ])) { low = p; found = true; }
            }
            if (is_rigged && face.mWeights && face.mPositions) base += face.mNumVertices;
        }
    }
    if (!found)
    {
        fail(asker, "nothing of that object is shown");
        return;
    }
    std::vector<FitPoint> cloth;
    if (!fitPosed(garment, gAgentAvatarp, cloth, nullptr))
    {
        fail(asker, "the garment's points could not be read");
        return;
    }
    size_t best = 0;
    for (size_t i = 1; i < cloth.size(); ++i)
        if ((cloth[i].posed - low).lengthSquared() < (cloth[best].posed - low).lengthSquared()) best = i;
    const F32* m = cloth[best].inv;
    const LLVector3 v = low - cloth[best].posed;
    const LLVector3 s(m[0] * v.mV[0] + m[1] * v.mV[1] + m[2] * v.mV[2], m[3] * v.mV[0] + m[4] * v.mV[1] + m[5] * v.mV[2],
                      m[6] * v.mV[0] + m[7] * v.mV[1] + m[8] * v.mV[2]);
    const LLVector3 at = cloth[best].bind + s;
    LLSD reply;
    reply["lowest"] = llsd::array(at.mV[0], at.mV[1], at.mV[2]);
    reply["from_nearest_point"] = v.length();
    reply["prims"] = seen;
    reply["hidden_faces"] = hidden;
    answer(asker, reply);
}

// local_texture prim=ID file=PNG [normal=PNG] [specular=PNG] [face=N]: a picture from a file on a worn prim's
// face (every face without face=), as the viewer's Local Textures do: seen in this viewer only, nothing
// uploaded, nothing paid, nothing told to the region. For trying a garment's textures before upload.
void doLocalTexture(const Asker& asker, const LLSD& request)
{
    LLViewerObject* prim = ownedPrim(asker, request);
    if (!prim) return;
    auto local = [](const std::string& file) -> LLUUID
    {
        if (file.empty()) return LLUUID::null;
        const LLUUID tracking = LLLocalBitmapMgr::getInstance()->addUnit(file);
        return tracking.isNull() ? LLUUID::null : LLLocalBitmapMgr::getInstance()->getWorldID(tracking);
    };
    const LLUUID diffuse = local(request["file"].asString());
    if (diffuse.isNull())
    {
        fail(asker, "the picture could not be read: " + request["file"].asString());
        return;
    }
    const LLUUID normal = local(request["normal"].asString()), specular = local(request["specular"].asString());
    const S32 faces = prim->getNumTEs();
    const S32 only = request.has("face") ? (S32)request["face"].asInteger() : -1;
    S32 set = 0;
    for (S32 f = 0; f < faces; ++f)
    {
        if (only >= 0 && f != only) continue;
        prim->setTETexture((U8)f, diffuse);
        if (normal.notNull() || specular.notNull())
        {
            LLMaterialPtr mat = new LLMaterial();
            if (normal.notNull()) mat->setNormalID(normal);
            if (specular.notNull()) mat->setSpecularID(specular);
            prim->setTEMaterialParams((U8)f, mat);
        }
        ++set;
    }
    LLSD reply;
    reply["faces"] = set;
    reply["of"] = faces;
    answer(asker, reply);
}

void doLocalMesh(const Asker& asker, const LLSD& request)
{
    LLPointer<LLViewerObject> prim = ownedPrim(asker, request);
    if (prim.isNull())
    {
        return;
    }
    // "state": what the viewer now takes this prim for -- a way to see, without a picture, whether a
    // mesh tried on it is still a mesh, still rigged, and at which level of detail.
    if (request["state"].asBoolean())
    {
        LLSD reply;
        LLVOVolume* vol = dynamic_cast<LLVOVolume*>(prim.get());
        reply["mesh"] = prim->isMesh();
        reply["rigged"] = prim->isRiggedMesh();
        reply["attachment"] = prim->isAttachment();
        reply["size"] = triple(prim->getScale());
        if (vol)
        {
            reply["local"] = vol->mIsLocalMesh;
            reply["lod"] = vol->getLOD();
            if (LLVolume* volume = vol->getVolume())
            {
                reply["faces"] = volume->getNumVolumeFaces();
                reply["loaded"] = volume->isMeshAssetLoaded();
                reply["unavailable"] = volume->isMeshAssetUnavaliable();
                reply["sculpt_type"] = (S32)volume->getParams().getSculptType();
                reply["sculpt_null"] = volume->getParams().getSculptID().isNull();
                S32 points = 0;
                for (S32 i = 0; i < volume->getNumVolumeFaces(); ++i)
                {
                    points += volume->getVolumeFace(i).mNumVertices;
                }
                reply["points"] = points;
            }
            if (const LLMeshSkinInfo* skin = vol->getSkinInfo())
            {
                reply["joints"] = (S32)skin->mJointNames.size();
                reply["bind_shape"] = LLSD::emptyArray();
                const F32* m = skin->mBindShapeMatrix.getF32ptr();
                for (S32 i = 0; i < 16; ++i)
                {
                    reply["bind_shape"].append(m[i]);
                }
            }
        }
        if (prim->mDrawable.notNull())
        {
            reply["drawn_rigged"] = prim->mDrawable->isState(LLDrawable::RIGGED);
            reply["drawn_faces"] = prim->mDrawable->getNumFaces();
            if (prim->mDrawable->getNumFaces() > 0 && prim->mDrawable->getFace(0))
            {
                reply["face_rigged"] = prim->mDrawable->getFace(0)->isState(LLFace::RIGGED);
            }
        }
        answer(asker, reply);
        return;
    }
    if (request["off"].asBoolean())
    {
        LLLocalMeshSystem::getInstance()->clearVObject(prim->getID());
        answer(asker, LLSD::emptyMap());
        return;
    }
    const std::string file = request["file"].asString();
    if (!LLFile::isfile(file))
    {
        fail(asker, "no file " + file);
        return;
    }
    LLLocalMeshFile::LLLocalMeshFileInfo info;
    if (localMeshFile(file, info))
    {
        if (info.mStatus != LLLocalMeshFile::STATUS_LOADING)
        {
            LLLocalMeshSystem::getInstance()->reloadFile(info.mLocalID);
        }
    }
    else
    {
        LLLocalMeshSystem::getInstance()->addFile(file, true);
    }
    const S32 index = (S32)request["index"].asInteger();
    const bool use_scale = request["scale"].asBoolean();
    // A prim that is no mesh is made one first, as Local Mesh's own "rez a prim for it" does: a
    // mesh with no asset to its name, which the region is told of as that button tells it. The
    // mesh store is asked for that nameless mesh and answers that there is none, which turns the
    // prim back into a box if the file's shape is already on it -- so the shape goes on a moment
    // later, once that answer has come and gone.
    F64 not_before = 0.0;
    if (!prim->isMesh())
    {
        LLVolume* volume = prim->getVolume();
        prim->setParameterEntryInUse(LLNetworkData::PARAMS_SCULPT, true, true);
        LLSculptParams* sculpt = prim->getSculptParams();
        if (!volume || !sculpt)
        {
            fail(asker, "this prim cannot carry a mesh");
            return;
        }
        LLVolumeParams params = volume->getParams();
        sculpt->setSculptTexture(LLUUID::null, LL_SCULPT_TYPE_MESH);
        params.setSculptID(LLUUID::null, LL_SCULPT_TYPE_MESH);
        prim->updateVolume(params);
        not_before = now() + 3.0;
    }
    waitFor(120.f,
            [file, not_before]()
            {
                LLLocalMeshFile::LLLocalMeshFileInfo info;
                return now() >= not_before && localMeshFile(file, info) && info.mStatus != LLLocalMeshFile::STATUS_LOADING;
            },
            [asker, prim, file, index, use_scale](bool late) mutable
            {
                LLLocalMeshFile::LLLocalMeshFileInfo info;
                if (late || !localMeshFile(file, info))
                {
                    fail(asker, "the file was not read in time");
                    return;
                }
                LLSD reply;
                reply["objects"] = LLSD::emptyArray();
                for (const std::string& name : info.mObjectList)
                {
                    reply["objects"].append(name);
                }
                reply["log"] = LLSD::emptyArray();
                for (const std::string& line : LLLocalMeshSystem::getInstance()->getFileLog(info.mLocalID))
                {
                    reply["log"].append(line);
                }
                if (info.mStatus != LLLocalMeshFile::STATUS_ACTIVE)
                {
                    reply["error"] = "the file could not be read as a mesh";
                    answer(asker, reply);
                    return;
                }
                if (prim->isDead() || index < 0 || index >= (S32)info.mObjectList.size())
                {
                    reply["error"] = prim->isDead() ? "the prim is gone" : "no object with that index in the file";
                    answer(asker, reply);
                    return;
                }
                LLLocalMeshSystem::getInstance()->applyVObject(prim->getID(), info.mLocalID, index, use_scale);
                prim->markForUpdate();
                reply["rigged"] = prim->isRiggedMesh();
                reply["size"] = triple(prim->getScale());
                answer(asker, reply);
            });
}

// The animations being tried, by file, and the hold on the avatar while one stands at a moment.
std::map<std::string, LLUUID> sLocalAnims;
LLAnimPauseRequest sAnimHold;

void stopLocalAnim(const LLUUID& id)
{
    gAgentAvatarp->stopMotion(id, true);
    gAgentAvatarp->removeMotion(id);
    LLKeyframeDataCache::removeKeyframeData(id);
}

// An animation file (.anim, or .bvh as the upload window reads it) played on your own avatar:
// only you see it, nothing is uploaded. "at" holds it still at that many seconds in, for a
// picture; "loop" overrides the file's; "stop" ends the one from "file", or all of them.
void doLocalAnim(const Asker& asker, const LLSD& request)
{
    const std::string file = request["file"].asString();
    sAnimHold = nullptr;
    if (request["stop"].asBoolean())
    {
        for (auto each = sLocalAnims.begin(); each != sLocalAnims.end();)
        {
            if (file.empty() || each->first == file)
            {
                stopLocalAnim(each->second);
                each = sLocalAnims.erase(each);
            }
            else
            {
                ++each;
            }
        }
        answer(asker, LLSD::emptyMap());
        return;
    }
    std::string bytes;
    {
        llifstream in(file.c_str(), std::ios::binary);
        if (!in.is_open())
        {
            fail(asker, "no file " + file);
            return;
        }
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    std::string lower(file);
    LLStringUtil::toLower(lower);
    if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".bvh") == 0)
    {
        ELoadStatus status = E_ST_OK;
        S32 line = 0;
        auto aliases = gAgentAvatarp->getJointAliases();
        LLBVHLoader loader(bytes.c_str(), status, line, aliases);
        if (!loader.isInitialized())
        {
            fail(asker, llformat("the BVH file was not understood (status %d, line %d)", (S32)status, line));
            return;
        }
        if (loader.getDuration() > MAX_ANIM_DURATION)
        {
            fail(asker, llformat("%.1f s is longer than an animation may be (%.0f s)", loader.getDuration(), MAX_ANIM_DURATION));
            return;
        }
        std::string packed(loader.getOutputSize(), '\0');
        LLDataPackerBinaryBuffer out((U8*)packed.data(), (S32)packed.size());
        loader.serialize(out);
        bytes.swap(packed);
    }
    auto old = sLocalAnims.find(file);
    if (old != sLocalAnims.end())
    {
        stopLocalAnim(old->second);
        sLocalAnims.erase(old);
    }
    LLUUID id;
    id.generate();
    LLKeyframeMotion* motion = dynamic_cast<LLKeyframeMotion*>(gAgentAvatarp->createMotion(id));
    LLDataPackerBinaryBuffer in((U8*)bytes.data(), (S32)bytes.size());
    if (!motion || !motion->deserialize(in, id, false))
    {
        gAgentAvatarp->removeMotion(id);
        LLKeyframeDataCache::removeKeyframeData(id);
        fail(asker, "the file is not an animation the viewer can play");
        return;
    }
    if (request.has("loop"))
    {
        motion->setLoop(request["loop"].asBoolean());
    }
    sLocalAnims[file] = id;
    const F32 at = (F32)request["at"].asReal();
    gAgentAvatarp->startMotion(id, request.has("at") ? at : 0.f);
    LLSD reply;
    reply["duration"] = motion->getDuration();
    reply["loop"] = (bool)motion->getLoop();
    reply["priority"] = (S32)motion->getPriority();
    if (request.has("at"))
    {
        // A frame for the motion to take its place, then the avatar is held as it stands.
        waitFor(0.3f, []() { return false; },
                [asker, reply](bool)
                {
                    sAnimHold = gAgentAvatarp->requestPause();
                    answer(asker, reply);
                });
        return;
    }
    answer(asker, reply);
}

// How each face of the worn HUDs stands with the renderer: its pool, its light, its alpha, and
// what its texture has loaded. Numbers only -- no names, no keys -- for finding why a HUD face
// draws wrong in the glasses.
void doHudFaces(const Asker& asker, const LLSD&)
{
    LLSD reply;
    LLSD faces = LLSD::emptyArray();
    if (!isAgentAvatarValid())
    {
        fail(asker, "no avatar yet");
        return;
    }
    S32 hud_no = 0;
    for (auto& point : gAgentAvatarp->mAttachmentPoints)
    {
        LLViewerJointAttachment* attachment = point.second;
        if (!attachment || !attachment->getIsHUDAttachment()) continue;
        for (auto& worn : attachment->mAttachedObjects)
        {
            if (worn.isNull()) continue;
            ++hud_no;
            std::vector<LLViewerObject*> parts{ worn.get() };
            for (auto& child : worn->getChildren()) parts.push_back(child.get());
            S32 prim_no = 0;
            for (LLViewerObject* part : parts)
            {
                ++prim_no;
                LLVOVolume* vol = dynamic_cast<LLVOVolume*>(part);
                if (!vol || vol->mDrawable.isNull()) continue;
                LLDrawable* drawable = vol->mDrawable;
                LLViewerOctreeGroup* group = drawable->getGroup();
                const LLVector3 scale = vol->getScale();
                for (S32 f = 0; f < drawable->getNumFaces(); ++f)
                {
                    LLFace* face = drawable->getFace(f);
                    const LLTextureEntry* te = face ? face->getTextureEntry() : nullptr;
                    if (!face || !te) continue;
                    LLSD row;
                    row["hud"] = hud_no;
                    row["prim"] = prim_no;
                    row["face"] = f;
                    row["size"] = llsd::array(scale.mV[0], scale.mV[1], scale.mV[2]);
                    row["pool"] = (S32)face->getPoolType();
                    row["fullbright"] = (S32)te->getFullbright();
                    row["glow"] = te->getGlow();
                    const LLColor4& c = te->getColor();
                    row["color"] = llsd::array(c.mV[0], c.mV[1], c.mV[2], c.mV[3]);
                    row["material"] = te->getMaterialParams().notNull();
                    row["alpha_mode"] = te->getMaterialParams().notNull() ? (S32)te->getMaterialParams()->getDiffuseAlphaMode() : -1;
                    row["gltf"] = te->getGLTFRenderMaterial() != nullptr;
                    row["vsize"] = face->getVirtualSize();
                    row["pixel_area"] = face->getPixelArea();
                    row["verts"] = (S32)face->getGeomCount();
                    row["has_vb"] = face->getVertexBuffer() != nullptr;
                    row["drawable_visible"] = (S32)drawable->getVisible();
                    row["group_visible"] = group ? (S32)group->getVisible(LLViewerCamera::sCurCameraID) : -1;
                    row["vol_visible"] = vol->isVisible();
                    if (LLViewerTexture* tex = face->getTexture())
                    {
                        row["tex_gl"] = tex->hasGLTexture();
                        row["tex_discard"] = tex->getDiscardLevel();
                        row["tex_components"] = (S32)tex->getComponents();
                        row["tex_full"] = llsd::array(tex->getFullWidth(), tex->getFullHeight());
                        row["tex_size"] = llsd::array(tex->getWidth(), tex->getHeight());
                        row["tex_boost"] = tex->getBoostLevel();
                        row["tex_missing"] = tex->isMissingAsset();
                        row["tex_max_vsize"] = tex->getMaxVirtualSize();
                        if (LLViewerFetchedTexture* fetched = dynamic_cast<LLViewerFetchedTexture*>(tex))
                        {
                            row["tex_desired"] = fetched->getDesiredDiscardLevel();
                            row["tex_fetching"] = fetched->isFetching();
                            row["tex_default"] = fetched == LLViewerFetchedTexture::sDefaultImagep.get();
                        }
                    }
                    faces.append(row);
                }
            }
        }
    }
    reply["faces"] = faces;
    reply["frame"] = (S32)LLDrawable::getCurrentFrame();
    reply["hud_frame"] = (S32)SpatiandStereo::hudVisibleFrame();
    reply["stereo"] = SpatiandStereo::isStereo();
    answer(asker, reply);
}

// The viewer's own upload window, opened on a file. For a model it can be filled as the owner
// would fill it -- the lower LODs each from its file, skin weights on, a cheap physics shape -- and
// the fee calculated; the price is told and nothing is paid. Upload is pressed only by a call of its
// own (press=true), sent once the owner has agreed that price, and only if the window still shows
// that same fee.

LLFloaterModelPreview* modelWindow()
{
    return LLFloaterReg::findTypedInstance<LLFloaterModelPreview>("upload_model");
}

// What the window's log says, as lines, and those that are errors or warnings.
void modelLog(LLFloaterModelPreview* window, LLSD& reply)
{
    LLSD lines = LLSD::emptyArray(), errors = LLSD::emptyArray();
    if (LLTextEditor* log = window->findChild<LLTextEditor>("log_text"))
    {
        std::istringstream in(log->getText());
        std::string line;
        while (std::getline(in, line))
        {
            LLStringUtil::trim(line);
            if (line.empty()) continue;
            lines.append(line);
            std::string lower = line;
            LLStringUtil::toLower(lower);
            if (lower.find("error") != std::string::npos || lower.find("warn") != std::string::npos
                || lower.find("fail") != std::string::npos || lower.find("invalid") != std::string::npos
                || lower.find("exceed") != std::string::npos)
            {
                errors.append(line);
            }
        }
    }
    reply["log"] = lines;
    reply["errors"] = errors;
    reply["no_model_errors"] = window->modelHasNoErrors();
}

void feeInto(LLFloaterModelPreview* window, LLSD& reply)
{
    const LLSD& fee = window->getModelPhysicsFee();
    if (fee.isMap() && fee.has("upload_price"))
    {
        reply["fee"] = fee["upload_price"].asInteger();
        reply["land_impact"] = ll_round(fee["resource_cost"].asReal() * 1000.0) / 1000.0;
        reply["streaming_cost"] = ll_round(fee["model_streaming_cost"].asReal() * 1000.0) / 1000.0;
        reply["physics_cost"] = ll_round(fee["physics_cost"].asReal() * 1000.0) / 1000.0;
        reply["server_cost"] = ll_round(fee["simulation_cost"].asReal() * 1000.0) / 1000.0;
    }
    reply["upload_allowed"] = window->isModelUploadAllowed();
}

// Each step waits for the one before: the window loads one file at a time.
void modelSteps(const Asker& asker, std::shared_ptr<std::vector<std::function<void(std::function<void(const std::string&)>)>>> steps,
                size_t at, LLSD reply)
{
    if (at >= steps->size())
    {
        LLFloaterModelPreview* window = modelWindow();
        if (!window)
        {
            fail(asker, "the upload window was closed");
            return;
        }
        feeInto(window, reply);
        modelLog(window, reply);
        answer(asker, reply);
        return;
    }
    (*steps)[at](
        [asker, steps, at, reply](const std::string& error)
        {
            if (!error.empty())
            {
                LLSD out = reply;
                out["ok"] = false;
                out["error"] = error;
                if (LLFloaterModelPreview* window = modelWindow())
                {
                    feeInto(window, out);
                    modelLog(window, out);
                }
                answer(asker, out);
                return;
            }
            modelSteps(asker, steps, at + 1, reply);
        });
}

// Loading a file into the window, and waiting until it is in.
void modelLoad(S32 lod, const std::string& file, std::function<void(const std::string&)> next)
{
    LLFloaterModelPreview* window = modelWindow();
    if (!window)
    {
        next("the upload window was closed");
        return;
    }
    if (window->isModelLoading())
    {
        next("the upload window is still loading");
        return;
    }
    window->loadModel(lod, file);
    const F64 started = now();
    waitFor(180.f,
            [started]()
            {
                LLFloaterModelPreview* w = modelWindow();
                return !w || (now() - started > 0.5 && !w->isModelLoading());
            },
            [next, file](bool late)
            {
                if (late) next("loading " + file + " took more than 3 minutes");
                else if (!modelWindow()) next("the upload window was closed");
                else
                {
                    // Let the window settle what the load changed (its LOD and option controls).
                    waitFor(0.5f, []() { return false; }, [next](bool) { next(""); });
                }
            });
}

void doUploadPress(const Asker& asker, const LLSD& request)
{
    LLFloaterModelPreview* window = modelWindow();
    if (!window || !window->getVisible())
    {
        fail(asker, "no model upload window is open");
        return;
    }
    const LLSD& fee = window->getModelPhysicsFee();
    if (!fee.isMap() || !fee.has("upload_price") || !fee.has("url") || fee["url"].asString().empty())
    {
        fail(asker, "no fee has been calculated for the window as it stands: calculate=true first");
        return;
    }
    if (!request.has("fee") || request["fee"].asInteger() != fee["upload_price"].asInteger())
    {
        fail(asker, llformat("press needs fee=%d, the price the owner agreed to, and the window's own fee is that",
                             fee["upload_price"].asInteger()));
        return;
    }
    LLButton* upload = window->findChild<LLButton>("ok_btn");
    if (!upload || !upload->getVisible() || !upload->getEnabled() || !window->isModelUploadAllowed())
    {
        LLSD out;
        out["ok"] = false;
        out["error"] = "the window does not allow Upload now";
        feeInto(window, out);
        modelLog(window, out);
        answer(asker, out);
        return;
    }
    LL_INFOS("SpatiWorldBridge") << "pressing Upload, fee L$" << fee["upload_price"].asInteger() << LL_ENDL;
    upload->onCommit();
    const LLSD paid = fee["upload_price"];
    // Uploaded, the window closes itself; failed, Upload is offered again.
    const F64 started = now();
    waitFor(300.f,
            [started]()
            {
                LLFloaterModelPreview* w = modelWindow();
                if (!w || !w->getVisible()) return true;
                LLButton* b = w->findChild<LLButton>("ok_btn");
                return now() - started > 2.0 && b && b->getVisible() && b->getEnabled();
            },
            [asker, paid](bool late)
            {
                LLFloaterModelPreview* w = modelWindow();
                LLSD out;
                if (!w || !w->getVisible())
                {
                    out["uploaded"] = true;
                    out["fee"] = paid;
                    out["note"] = "the new item is in the inventory's Objects folder (or the folder the window was given)";
                    answer(asker, out);
                    return;
                }
                out["ok"] = false;
                out["error"] = late ? "the upload did not finish in 5 minutes" : "the upload failed";
                modelLog(w, out);
                answer(asker, out);
            });
}

void doUpload(const Asker& asker, const LLSD& request)
{
    if (request["press"].asBoolean())
    {
        doUploadPress(asker, request);
        return;
    }
    const std::string file = request["file"].asString();
    if (!LLFile::isfile(file))
    {
        fail(asker, "no file " + file);
        return;
    }
    std::string ext = gDirUtilp->getExtension(file);
    LLStringUtil::toLower(ext);
    LLSD args;
    args["filename"] = file;
    LLSD reply;
    if (ext == "dae" || ext == "gltf" || ext == "glb")
    {
        LLFloaterModelPreview* window = dynamic_cast<LLFloaterModelPreview*>(LLFloaterReg::getInstance("upload_model"));
        if (!window || window->isModelLoading())
        {
            fail(asker, "the model upload window is busy");
            return;
        }
        reply["window"] = "upload_model";
        const bool fill = request.has("lods") || request["skin"].asBoolean() || request.has("physics")
                          || request["calculate"].asBoolean();
        if (!fill)
        {
            window->loadModel(LLModel::LOD_HIGH, file);
            reply["waits_for"] = "the owner, who presses Upload in the viewer";
            answer(asker, reply);
            return;
        }
        // Medium, Low, Lowest, in that order, as the LOD tabs' "Load from file".
        std::vector<std::string> lods;
        for (LLSD::array_const_iterator it = request["lods"].beginArray(); it != request["lods"].endArray(); ++it)
        {
            lods.push_back(it->asString());
        }
        if (lods.size() > 3)
        {
            fail(asker, "lods is up to three files: Medium, Low, Lowest");
            return;
        }
        for (const std::string& lod_file : lods)
        {
            if (!LLFile::isfile(lod_file))
            {
                fail(asker, "no file " + lod_file);
                return;
            }
        }
        // The physics shape, as the Physics tab's first choice offers it.
        static const std::map<std::string, S32> physics_choices = {
            { "high", 1 }, { "medium", 2 }, { "low", 3 }, { "lowest", 4 }, { "cube", 5 }, { "hexagon", 6 }, { "box", 8 },
        };
        S32 physics = -1;
        if (request.has("physics"))
        {
            auto found = physics_choices.find(request["physics"].asString());
            if (found == physics_choices.end())
            {
                fail(asker, "physics is one of high, medium, low, lowest, cube, hexagon, box");
                return;
            }
            physics = found->second;
        }
        const bool skin = request["skin"].asBoolean();
        const bool calculate = request["calculate"].asBoolean();
        typedef std::function<void(const std::string&)> Next;
        auto steps = std::make_shared<std::vector<std::function<void(Next)>>>();
        steps->push_back([file](Next next) { modelLoad(LLModel::LOD_HIGH, file, next); });
        static const S32 lod_of[3] = { LLModel::LOD_MEDIUM, LLModel::LOD_LOW, LLModel::LOD_IMPOSTOR };
        for (size_t i = 0; i < lods.size(); ++i)
        {
            const std::string lod_file = lods[i];
            const S32 lod = lod_of[i];
            steps->push_back([lod, lod_file](Next next) { modelLoad(lod, lod_file, next); });
        }
        if (skin)
        {
            steps->push_back(
                [](Next next)
                {
                    LLFloaterModelPreview* window = modelWindow();
                    LLCheckBoxCtrl* box = window ? window->findChild<LLCheckBoxCtrl>("upload_skin") : nullptr;
                    if (!box)
                    {
                        next("the window has no skin weights option");
                        return;
                    }
                    if (!box->getEnabled())
                    {
                        next("skin weights cannot be included: the model has no skin");
                        return;
                    }
                    if (!box->get())
                    {
                        box->set(true);
                        box->onCommit();
                    }
                    next("");
                });
        }
        if (physics >= 0)
        {
            steps->push_back(
                [physics](Next next)
                {
                    LLFloaterModelPreview* window = modelWindow();
                    LLComboBox* combo = window ? window->findChild<LLComboBox>("physics_lod_combo") : nullptr;
                    if (!combo || physics >= combo->getItemCount())
                    {
                        next("the window has no such physics choice");
                        return;
                    }
                    combo->setCurrentByIndex(physics);
                    combo->onCommit();
                    // "box" loads a file of its own, the others are at once.
                    const F64 started = now();
                    waitFor(60.f,
                            [started]()
                            {
                                LLFloaterModelPreview* w = modelWindow();
                                return !w || (now() - started > 0.5 && !w->isModelLoading());
                            },
                            [next](bool late) { next(late ? "the physics shape did not load in a minute" : ""); });
                });
        }
        if (calculate)
        {
            steps->push_back(
                [](Next next)
                {
                    LLFloaterModelPreview* window = modelWindow();
                    LLButton* button = window ? window->findChild<LLButton>("calculate_btn") : nullptr;
                    if (!button || !button->getVisible() || !button->getEnabled())
                    {
                        next("the window does not offer Calculate weights & fee now (see errors)");
                        return;
                    }
                    button->onCommit();
                    const F64 started = now();
                    waitFor(120.f,
                            [started]()
                            {
                                LLFloaterModelPreview* w = modelWindow();
                                if (!w) return true;
                                const LLSD& fee = w->getModelPhysicsFee();
                                if (fee.isMap() && fee.has("upload_price")) return true;
                                // Refused: the button is offered again.
                                LLButton* b = w->findChild<LLButton>("calculate_btn");
                                return now() - started > 2.0 && b && b->getVisible();
                            },
                            [next](bool late)
                            {
                                LLFloaterModelPreview* w = modelWindow();
                                if (!w) next("the upload window was closed");
                                else if (late) next("no fee came in two minutes");
                                else if (!w->getModelPhysicsFee().has("upload_price")) next("the region gave no fee (see errors)");
                                else
                                {
                                    // The window takes the fee's upload address a frame later.
                                    waitFor(5.f,
                                            []()
                                            {
                                                LLFloaterModelPreview* m = modelWindow();
                                                return !m || m->isModelUploadAllowed();
                                            },
                                            [next](bool) { next(""); });
                                }
                            });
                });
        }
        reply["waits_for"] = calculate ? "the owner's yes to the fee, then upload press=true fee=N"
                                       : "the owner, who presses Upload in the viewer";
        modelSteps(asker, steps, 0, reply);
        return;
    }
    else if (ext == "anim" || ext == "bvh")
    {
        reply["window"] = ext == "anim" ? "upload_anim_anim" : "upload_anim_bvh";
        LLFloaterReg::showInstance(reply["window"].asString(), args);
    }
    else if (ext == "png" || ext == "tga" || ext == "jpg" || ext == "jpeg" || ext == "bmp")
    {
        reply["window"] = "upload_image";
        LLFloaterReg::showInstance("upload_image", args);
    }
    else
    {
        fail(asker, "no upload window for ." + ext);
        return;
    }
    reply["waits_for"] = "the owner, who presses Upload in the viewer";
    answer(asker, reply);
}

//-------------------------------------------------------------------------------------------------
// The body's shape, and the inventory.
//
// An account may be a private one. Nothing here says whose inventory it is; a listing or a search
// is of the folder asked for and never of everything; calling cards, which are named after other
// people, are left out; and a shape is told as its sliders and nothing else.

// To `places` decimals, as the nearest double, so that 2.8 is told as 2.8.
F64 rounded(F64 value, S32 places)
{
    const F64 scale = std::pow(10.0, places);
    return std::round(value * scale) / scale;
}

LLViewerWearable* wornShape(std::string& why)
{
    if (!gAgentWearables.areWearablesLoaded())
    {
        why = "what is worn is not loaded yet";
        return nullptr;
    }
    LLViewerWearable* shape = gAgentWearables.getViewerWearable(LLWearableType::WT_SHAPE, 0);
    if (!shape)
    {
        why = "no shape is worn";
    }
    return shape;
}

// The sliders the appearance editor shows for a shape: the ones that can be moved, in one of its
// tabs, for a body of the avatar's sex.
std::vector<LLViewerVisualParam*> shapeSliders(LLViewerWearable* shape)
{
    std::vector<LLViewerVisualParam*> sliders;
    LLWearable::visual_param_vec_t params;
    shape->getVisualParams(params);
    const ESex sex = gAgentAvatarp->getSex();
    for (LLVisualParam* each : params)
    {
        LLViewerVisualParam* param = static_cast<LLViewerVisualParam*>(each);
        if (param->getID() != -1 && param->isTweakable() && (param->getSex() & sex)
            && param->getEditGroup().compare(0, 6, "shape_") == 0)
        {
            sliders.push_back(param);
        }
    }
    std::sort(sliders.begin(), sliders.end(),
              [](LLViewerVisualParam* a, LLViewerVisualParam* b) { return a->getID() < b->getID(); });
    return sliders;
}

// A slider as the editor shows it: `value` is where it stands from 0 to 100, `weight` what the
// shape keeps for it.
LLSD sliderOf(LLViewerVisualParam* param)
{
    LLSD slider;
    slider["id"] = param->getID();
    slider["name"] = param->getName();
    if (!param->getDisplayName().empty() && param->getDisplayName() != param->getName())
    {
        slider["label"] = param->getDisplayName();
    }
    slider["tab"] = param->getEditGroup().substr(6);
    const F32 low = param->getMinWeight(), high = param->getMaxWeight();
    slider["value"] = rounded(high > low ? (param->getWeight() - low) / (high - low) * 100.f : 0.f, 2);
    slider["weight"] = rounded(param->getWeight(), 4);
    slider["min"] = rounded(low, 4);
    slider["max"] = rounded(high, 4);
    return slider;
}

// A slider by its number, or by its name or label whatever the capitals.
LLViewerVisualParam* findSlider(const std::vector<LLViewerVisualParam*>& sliders, const std::string& key, std::string& why)
{
    if (!key.empty() && key.find_first_not_of("0123456789") == std::string::npos)
    {
        const S32 id = atoi(key.c_str());
        for (LLViewerVisualParam* param : sliders)
        {
            if (param->getID() == id)
            {
                return param;
            }
        }
        why = "the shape has no slider " + key;
        return nullptr;
    }
    std::vector<LLViewerVisualParam*> found;
    for (LLViewerVisualParam* param : sliders)
    {
        if (LLStringUtil::compareInsensitive(param->getName(), key) == 0
            || LLStringUtil::compareInsensitive(param->getDisplayName(), key) == 0)
        {
            found.push_back(param);
        }
    }
    if (found.size() == 1)
    {
        return found[0];
    }
    if (found.empty())
    {
        why = "the shape has no slider '" + key + "'";
        return nullptr;
    }
    why = "more than one slider is '" + key + "': say which by id (";
    for (LLViewerVisualParam* param : found)
    {
        why += llformat("%d ", param->getID());
    }
    why.back() = ')';
    return nullptr;
}

// Sliders moved and not yet saved are held the way the appearance editor holds them: the avatar
// is being edited, so what the region says it looks like does not undo them, and nothing is sent
// of how it looks until that ends. True while that is this bridge's doing and not the editor's.
bool sShapeEditing = false;

void beginShapeEdit()
{
    if (!gAgentAvatarp->isEditingAppearance())
    {
        LLVOAvatarSelf::onCustomizeStart(true);
        sShapeEditing = true;
    }
}

void endShapeEdit()
{
    if (sShapeEditing && gAgentAvatarp->isEditingAppearance())
    {
        LLVOAvatarSelf::onCustomizeEnd(true);
    }
    sShapeEditing = false;
}

// The editor's own sliders, should it be open, follow.
void refreshShapeEditor()
{
    if (LLSidepanelAppearance* panel = dynamic_cast<LLSidepanelAppearance*>(LLFloaterSidePanelContainer::findPanel("appearance")))
    {
        panel->updateScrollingPanelList();
    }
}

LLSD shapeState(LLViewerWearable* shape)
{
    LLSD state;
    state["item"] = shape->getItemID();
    state["modifiable"] = gAgentWearables.isWearableModifiable(LLWearableType::WT_SHAPE, 0);
    state["copyable"] = gAgentWearables.isWearableCopyable(LLWearableType::WT_SHAPE, 0);
    state["unsaved"] = shape->isDirty();
    return state;
}

void doShape(const Asker& asker, const LLSD& request)
{
    std::string why;
    LLViewerWearable* shape = wornShape(why);
    if (!shape)
    {
        fail(asker, why);
        return;
    }
    const std::vector<LLViewerVisualParam*> sliders = shapeSliders(shape);
    LLSD list = LLSD::emptyArray();
    const LLSD& names = request["names"];
    if (names.isArray() && names.size() > 0)
    {
        for (LLSD::array_const_iterator it = names.beginArray(); it != names.endArray(); ++it)
        {
            LLViewerVisualParam* param = findSlider(sliders, it->asString(), why);
            if (!param)
            {
                fail(asker, why);
                return;
            }
            list.append(sliderOf(param));
        }
    }
    else
    {
        for (LLViewerVisualParam* param : sliders)
        {
            list.append(sliderOf(param));
        }
    }
    LLSD reply = shapeState(shape);
    reply["sliders"] = list;
    answer(asker, reply);
}

// Saved as the editor's Save and Save As save it. `reply` is what is already known to tell.
void saveShape(const Asker& asker, const std::string& as_name, const LLUUID& folder, LLSD reply)
{
    std::string why;
    LLViewerWearable* shape = wornShape(why);
    if (!shape)
    {
        fail(asker, why);
        return;
    }
    const LLWearableType::EType type = LLWearableType::WT_SHAPE;
    const LLUUID old_item = shape->getItemID();
    // The link to it among what is worn, and what that link says of it.
    LLInventoryItem* link_item = nullptr;
    std::string description;
    LLInventoryModel::item_array_t links = LLAppearanceMgr::instance().findCOFItemLinks(old_item);
    if (!links.empty())
    {
        link_item = links.at(0).get();
        if (link_item && link_item->getIsLinkType())
        {
            description = link_item->getActualDescription();
        }
    }

    if (as_name.empty())
    {
        if (!shape->isDirty())
        {
            endShapeEdit();
            reply["item"] = old_item;
            reply["saved"] = false; // Nothing to save.
            reply["unsaved"] = false;
            answer(asker, reply);
            return;
        }
        if (!gAgentWearables.isWearableModifiable(type, 0))
        {
            fail(asker, "the worn shape cannot be modified");
            return;
        }
        beginShapeEdit();
        if (link_item)
        {
            // Another link in place of the old one, so that what bakes the avatar's looks hears
            // of the change.
            LLInventoryObject::const_object_list_t links_to_make;
            links_to_make.push_back(LLConstPointer<LLInventoryObject>(link_item));
            link_inventory_array(LLAppearanceMgr::instance().getCOF(), links_to_make, gAgentAvatarp->mEndCustomizeCallback);
            remove_inventory_item(link_item->getUUID(), gAgentAvatarp->mEndCustomizeCallback);
        }
        gAgentWearables.saveWearable(type, 0, true, "");
        waitFor(30.f,
                [old_item, type]()
                {
                    LLViewerInventoryItem* item = gInventory.getItem(old_item);
                    LLViewerWearable* worn = gAgentWearables.getViewerWearable(type, 0);
                    return item && worn && worn->getItemID() == old_item && item->getAssetUUID() == worn->getAssetID();
                },
                [asker, reply, old_item](bool late) mutable
                {
                    endShapeEdit();
                    reply["item"] = old_item;
                    reply["saved"] = true;
                    // Sent either way; late, the inventory has not yet said the item is the new one.
                    reply["confirmed"] = !late;
                    reply["unsaved"] = false;
                    answer(asker, reply);
                });
        return;
    }

    if (as_name.size() > (size_t)DB_INV_ITEM_NAME_STR_LEN)
    {
        fail(asker, "a name is 63 characters at most");
        return;
    }
    if (!gAgentWearables.isWearableCopyable(type, 0))
    {
        fail(asker, "the worn shape cannot be copied");
        return;
    }
    beginShapeEdit();
    LLAppearanceMgr::instance().removeCOFItemLinks(old_item, gAgentAvatarp->mEndCustomizeCallback);
    gAgentWearables.saveWearableAs(type, 0, as_name, description, false, false);
    waitFor(30.f,
            [old_item, type]()
            {
                const LLUUID now_worn = gAgentWearables.getWearableItemID(type, 0);
                return now_worn.notNull() && now_worn != old_item && LLAppearanceMgr::instance().isLinkedInCOF(now_worn);
            },
            [asker, reply, old_item, folder, type](bool late) mutable
            {
                const LLUUID now_worn = gAgentWearables.getWearableItemID(type, 0);
                if (late && (now_worn.isNull() || now_worn == old_item))
                {
                    // The old one is worn still: its link back among what is worn.
                    if (!LLAppearanceMgr::instance().isLinkedInCOF(old_item))
                    {
                        LLAppearanceMgr::instance().addCOFItemLink(old_item, gAgentAvatarp->mEndCustomizeCallback);
                    }
                    endShapeEdit();
                    fail(asker, "the new shape was not made in time");
                    return;
                }
                endShapeEdit();
                LLViewerInventoryItem* item = gInventory.getItem(now_worn);
                if (item && folder.notNull() && item->getParentUUID() != folder)
                {
                    gInventory.changeItemParent(item, folder, false);
                }
                reply["item"] = now_worn;
                reply["was"] = old_item;
                reply["saved"] = true;
                reply["unsaved"] = false;
                answer(asker, reply);
            });
}

//-------------------------------------------------------------------------------------------------
// The inventory.

bool hiddenItem(const LLViewerInventoryItem* item)
{
    return item->getType() == LLAssetType::AT_CALLINGCARD;
}

bool inOwnInventory(const LLUUID& id)
{
    const LLUUID& root = gInventory.getRootFolderID();
    return id == root || gInventory.isObjectDescendentOf(id, root);
}

// Where something is, from the top of the inventory: "Clothing/Summer".
std::string pathOf(const LLUUID& id)
{
    const LLUUID& root = gInventory.getRootFolderID();
    std::string path;
    LLUUID at = id;
    for (S32 guard = 0; guard < 64 && at.notNull() && at != root; ++guard)
    {
        const LLInventoryObject* object = gInventory.getObject(at);
        if (!object)
        {
            break;
        }
        path = path.empty() ? object->getName() : object->getName() + "/" + path;
        at = object->getParentUUID();
    }
    return path;
}

using Found = std::function<void(const LLUUID& id, bool folder)>;

// Down a path, a name at a time. A folder whose contents have not come yet is asked for, once.
void walkPath(const Asker& asker, std::shared_ptr<std::vector<std::string>> parts, size_t index, LLUUID at, bool fetched, Found then)
{
    while (index < parts->size())
    {
        const std::string& want = (*parts)[index];
        const bool last = index + 1 == parts->size();
        LLInventoryModel::cat_array_t* cats = nullptr;
        LLInventoryModel::item_array_t* items = nullptr;
        gInventory.getDirectDescendentsOf(at, cats, items);
        // Named exactly, or else whatever the capitals.
        std::vector<std::pair<LLUUID, bool>> exact, loose;
        auto look = [&](const LLUUID& id, const std::string& name, bool folder)
        {
            if (name == want)
            {
                exact.emplace_back(id, folder);
            }
            else if (LLStringUtil::compareInsensitive(name, want) == 0)
            {
                loose.emplace_back(id, folder);
            }
        };
        if (cats)
        {
            for (const LLPointer<LLViewerInventoryCategory>& cat : *cats)
            {
                look(cat->getUUID(), cat->getName(), true);
            }
        }
        if (last && items)
        {
            for (const LLPointer<LLViewerInventoryItem>& item : *items)
            {
                if (!hiddenItem(item))
                {
                    look(item->getUUID(), item->getName(), false);
                }
            }
        }
        std::vector<std::pair<LLUUID, bool>> found = exact.empty() ? loose : exact;
        if (found.size() > 1)
        {
            // A folder of the inventory's own (Body Parts, Objects...) with others named the same,
            // yours or a stray second one of that kind: the name means the one the viewer itself
            // uses for that kind.
            std::vector<std::pair<LLUUID, bool>> own;
            for (const auto& each : found)
            {
                const LLViewerInventoryCategory* cat = each.second ? gInventory.getCategory(each.first) : nullptr;
                if (cat && LLFolderType::lookupIsProtectedType(cat->getPreferredType())
                    && gInventory.findCategoryUUIDForType(cat->getPreferredType()) == each.first)
                {
                    own.push_back(each);
                }
            }
            if (own.size() == 1)
            {
                found = own;
            }
        }
        const std::string where = at == gInventory.getRootFolderID() ? "the top of the inventory" : "'" + pathOf(at) + "'";
        if (found.size() == 1)
        {
            if (!found[0].second)
            {
                then(found[0].first, false);
                return;
            }
            at = found[0].first;
            ++index;
            fetched = false;
            continue;
        }
        if (found.size() > 1)
        {
            fail(asker, llformat("%d things are named '%s' in ", (S32)found.size(), want.c_str()) + where + ": say which by its id");
            return;
        }
        if (!fetched && !gInventory.isCategoryComplete(at))
        {
            LLInventoryModelBackgroundFetch::instance().start(at, false);
            waitFor(20.f, [at]() { return gInventory.isCategoryComplete(at); },
                    [asker, parts, index, at, then](bool) { walkPath(asker, parts, index, at, true, then); });
            return;
        }
        fail(asker, "no '" + want + "' in " + where);
        return;
    }
    then(at, true);
}

// A folder or an item, said by its id or by its path from the top of the inventory
// ("Clothing/Summer/blue dress"; "/" alone is the top).
void findInInventory(const Asker& asker, const LLSD& what, const std::string& key, Found then)
{
    const std::string text = what.asString();
    if (text.empty())
    {
        fail(asker, "which? " + key + "=PATH from the top of the inventory, or an id");
        return;
    }
    if (LLUUID::validate(text))
    {
        const LLUUID id(text);
        if (gInventory.getCategory(id))
        {
            then(id, true);
        }
        else if (LLViewerInventoryItem* item = gInventory.getItem(id); item && !hiddenItem(item))
        {
            then(id, false);
        }
        else
        {
            fail(asker, "nothing in the inventory has the id " + text);
        }
        return;
    }
    auto parts = std::make_shared<std::vector<std::string>>();
    size_t from = 0;
    while (from <= text.size())
    {
        size_t to = text.find('/', from);
        if (to == std::string::npos)
        {
            to = text.size();
        }
        std::string part = text.substr(from, to - from);
        LLStringUtil::trim(part);
        if (!part.empty())
        {
            parts->push_back(part);
        }
        from = to + 1;
    }
    if (!parts->empty() && LLStringUtil::compareInsensitive(parts->front(), "My Inventory") == 0)
    {
        parts->erase(parts->begin());
    }
    walkPath(asker, parts, 0, gInventory.getRootFolderID(), false, then);
}

// A folder of your own that things can be put in.
void findOwnFolder(const Asker& asker, const LLSD& what, const std::string& key, std::function<void(const LLUUID&)> then)
{
    findInInventory(asker, what, key,
                    [asker, key, then](const LLUUID& id, bool folder)
                    {
                        if (!folder)
                        {
                            fail(asker, key + " is an item, not a folder");
                        }
                        else if (!inOwnInventory(id))
                        {
                            fail(asker, key + " is not in your own inventory");
                        }
                        else if (id == LLAppearanceMgr::instance().getCOF()
                                 || gInventory.isObjectDescendentOf(id, LLAppearanceMgr::instance().getCOF()))
                        {
                            fail(asker, "what is worn is kept by wearing and taking off, not by putting things in its folder");
                        }
                        else
                        {
                            then(id);
                        }
                    });
}

// The contents of a folder (and of all inside it, if asked) fetched, or as much as came in time.
void fetchThen(const LLUUID& id, bool all_inside, F32 seconds, std::function<void(bool complete)> then)
{
    auto complete = [id, all_inside]()
    {
        if (!gInventory.isCategoryComplete(id))
        {
            return false;
        }
        if (all_inside)
        {
            LLInventoryModel::cat_array_t cats;
            LLInventoryModel::item_array_t items;
            gInventory.collectDescendents(id, cats, items, LLInventoryModel::INCLUDE_TRASH);
            for (const LLPointer<LLViewerInventoryCategory>& cat : cats)
            {
                if (!gInventory.isCategoryComplete(cat->getUUID()))
                {
                    return false;
                }
            }
        }
        return true;
    };
    if (complete())
    {
        then(true);
        return;
    }
    LLInventoryModelBackgroundFetch::instance().start(id, all_inside);
    auto next_look = std::make_shared<F64>(0.0);
    waitFor(seconds,
            [complete, next_look]()
            {
                if (now() < *next_look)
                {
                    return false;
                }
                *next_look = now() + 0.25;
                return complete();
            },
            [then](bool late) { then(!late); });
}

LLSD itemEntry(LLViewerInventoryItem* item)
{
    LLSD entry;
    entry["item"] = item->getUUID();
    entry["name"] = item->getName();
    const char* type = LLAssetType::lookup(item->getType());
    entry["type"] = item->isWearableType() ? LLWearableType::getInstance()->getTypeName(item->getWearableType())
                                           : std::string(type ? type : "?");
    if (item->getIsLinkType())
    {
        entry["link_to"] = item->getLinkedUUID();
    }
    if (get_is_item_worn(item->getUUID()))
    {
        entry["worn"] = true;
    }
    // What you may do with it: copy, modify, transfer.
    const LLPermissions& perms = item->getPermissions();
    std::string may;
    if (perms.allowCopyBy(gAgent.getID(), gAgent.getGroupID()))
    {
        may += 'c';
    }
    if (perms.allowModifyBy(gAgent.getID(), gAgent.getGroupID()))
    {
        may += 'm';
    }
    if (perms.allowOperationBy(PERM_TRANSFER, gAgent.getID()))
    {
        may += 't';
    }
    entry["may"] = may;
    return entry;
}

// A folder's contents, `depth` folders down. `left` is how many more entries will be told.
LLSD folderEntry(const LLUUID& id, S32 depth, S32& left)
{
    LLSD entry;
    entry["folder"] = id;
    if (LLViewerInventoryCategory* cat = gInventory.getCategory(id))
    {
        entry["name"] = cat->getName();
    }
    if (depth <= 0)
    {
        return entry;
    }
    LLInventoryModel::cat_array_t* cats = nullptr;
    LLInventoryModel::item_array_t* items = nullptr;
    gInventory.getDirectDescendentsOf(id, cats, items);
    LLSD folders = LLSD::emptyArray(), contents = LLSD::emptyArray();
    if (cats)
    {
        for (const LLPointer<LLViewerInventoryCategory>& cat : *cats)
        {
            if (left-- <= 0)
            {
                break;
            }
            folders.append(folderEntry(cat->getUUID(), depth - 1, left));
        }
    }
    if (items)
    {
        for (const LLPointer<LLViewerInventoryItem>& item : *items)
        {
            if (hiddenItem(item))
            {
                continue;
            }
            if (left-- <= 0)
            {
                break;
            }
            contents.append(itemEntry(item));
        }
    }
    entry["folders"] = folders;
    entry["items"] = contents;
    if (!gInventory.isCategoryComplete(id))
    {
        entry["complete"] = false;
    }
    return entry;
}

constexpr S32 LIST_MOST = 2000;
constexpr S32 FIND_MOST = 200;

void doInvList(const Asker& asker, const LLSD& request)
{
    const S32 depth = request.has("depth") ? llclamp((S32)request["depth"].asInteger(), 1, 4) : 1;
    findInInventory(asker, request["folder"], "folder",
                    [asker, depth](const LLUUID& id, bool folder)
                    {
                        if (!folder)
                        {
                            fail(asker, "folder is an item, not a folder");
                            return;
                        }
                        if (id == gInventory.getRootFolderID() && depth > 1)
                        {
                            fail(asker, "the whole inventory is not listed: name a folder in it (the top itself only one deep)");
                            return;
                        }
                        fetchThen(id, depth > 1, 20.f,
                                  [asker, id, depth](bool complete)
                                  {
                                      S32 left = LIST_MOST;
                                      LLSD reply = folderEntry(id, depth, left);
                                      reply["path"] = pathOf(id);
                                      if (!complete)
                                      {
                                          reply["complete"] = false; // Not all of it came in time.
                                      }
                                      if (left < 0)
                                      {
                                          reply["more"] = true; // Cut short: ask for a folder inside it.
                                      }
                                      answer(asker, reply);
                                  });
                    });
}

void doInvFind(const Asker& asker, const LLSD& request)
{
    std::string name = request["name"].asString();
    LLStringUtil::trim(name);
    if (name.empty())
    {
        fail(asker, "find what? name=TEXT (part of a name; exact=true for the whole of it)");
        return;
    }
    const bool exact = request["exact"].asBoolean();
    const std::string type = request["type"].asString();
    findInInventory(asker, request["folder"], "folder",
                    [asker, name, exact, type](const LLUUID& id, bool folder)
                    {
                        if (!folder)
                        {
                            fail(asker, "folder is an item, not a folder");
                            return;
                        }
                        if (id == gInventory.getRootFolderID())
                        {
                            fail(asker, "a search is of a folder you name, never of the whole inventory");
                            return;
                        }
                        fetchThen(id, true, 30.f,
                                  [asker, id, name, exact, type](bool complete)
                                  {
                                      std::string wanted = name;
                                      LLStringUtil::toLower(wanted);
                                      auto matches = [&](const std::string& has)
                                      {
                                          std::string lower = has;
                                          LLStringUtil::toLower(lower);
                                          return exact ? lower == wanted : lower.find(wanted) != std::string::npos;
                                      };
                                      LLInventoryModel::cat_array_t cats;
                                      LLInventoryModel::item_array_t items;
                                      gInventory.collectDescendents(id, cats, items, LLInventoryModel::INCLUDE_TRASH);
                                      LLSD found = LLSD::emptyArray();
                                      bool more = false;
                                      if (type.empty() || type == "folder")
                                      {
                                          for (const LLPointer<LLViewerInventoryCategory>& cat : cats)
                                          {
                                              if (matches(cat->getName()))
                                              {
                                                  if (found.size() >= FIND_MOST)
                                                  {
                                                      more = true;
                                                      break;
                                                  }
                                                  LLSD entry;
                                                  entry["folder"] = cat->getUUID();
                                                  entry["name"] = cat->getName();
                                                  entry["path"] = pathOf(cat->getUUID());
                                                  found.append(entry);
                                              }
                                          }
                                      }
                                      if (type != "folder")
                                      {
                                          for (const LLPointer<LLViewerInventoryItem>& item : items)
                                          {
                                              if (hiddenItem(item) || !matches(item->getName()))
                                              {
                                                  continue;
                                              }
                                              LLSD entry = itemEntry(item);
                                              if (!type.empty() && entry["type"].asString() != type)
                                              {
                                                  continue;
                                              }
                                              if (found.size() >= FIND_MOST)
                                              {
                                                  more = true;
                                                  break;
                                              }
                                              entry["path"] = pathOf(item->getUUID());
                                              found.append(entry);
                                          }
                                      }
                                      LLSD reply;
                                      reply["found"] = found;
                                      reply["folder"] = id;
                                      if (!complete)
                                      {
                                          reply["complete"] = false;
                                      }
                                      if (more)
                                      {
                                          reply["more"] = true;
                                      }
                                      answer(asker, reply);
                                  });
                    });
}

void doInvMkdir(const Asker& asker, const LLSD& request)
{
    std::string name = request["name"].asString();
    LLStringUtil::trim(name);
    if (name.empty() || name.size() > (size_t)DB_INV_ITEM_NAME_STR_LEN)
    {
        fail(asker, "name=NAME for the new folder (63 characters at most), folder=the one it goes in");
        return;
    }
    findOwnFolder(asker, request["folder"], "folder",
                  [asker, name](const LLUUID& parent)
                  {
                      // One of that name there already is the one meant.
                      LLInventoryModel::cat_array_t* cats = nullptr;
                      LLInventoryModel::item_array_t* items = nullptr;
                      gInventory.getDirectDescendentsOf(parent, cats, items);
                      if (cats)
                      {
                          for (const LLPointer<LLViewerInventoryCategory>& cat : *cats)
                          {
                              if (cat->getName() == name)
                              {
                                  LLSD reply;
                                  reply["folder"] = cat->getUUID();
                                  reply["path"] = pathOf(cat->getUUID());
                                  reply["was_there"] = true;
                                  answer(asker, reply);
                                  return;
                              }
                          }
                      }
                      auto made = std::make_shared<LLUUID>();
                      auto done = std::make_shared<bool>(false);
                      gInventory.createNewCategory(parent, LLFolderType::FT_NONE, name,
                                                   [made, done](const LLUUID& id)
                                                   {
                                                       *made = id;
                                                       *done = true;
                                                   });
                      waitFor(20.f, [done]() { return *done; },
                              [asker, made](bool)
                              {
                                  if (made->isNull())
                                  {
                                      fail(asker, "the folder was not made");
                                      return;
                                  }
                                  LLSD reply;
                                  reply["folder"] = *made;
                                  reply["path"] = pathOf(*made);
                                  answer(asker, reply);
                              });
                  });
}

void doInvCopy(const Asker& asker, const LLSD& request)
{
    const std::string name = request["name"].asString();
    if (name.size() > (size_t)DB_INV_ITEM_NAME_STR_LEN)
    {
        fail(asker, "a name is 63 characters at most");
        return;
    }
    const LLSD to = request["to"];
    findInInventory(asker, request["item"], "item",
                    [asker, name, to](const LLUUID& id, bool folder)
                    {
                        if (folder)
                        {
                            fail(asker, "item is a folder: items are copied, one at a time");
                            return;
                        }
                        findOwnFolder(asker, to, "to",
                                      [asker, name, id](const LLUUID& to_id)
                                      {
                                          LLViewerInventoryItem* item = gInventory.getItem(id);
                                          if (!item)
                                          {
                                              fail(asker, "the item is gone");
                                              return;
                                          }
                                          if (item->getIsLinkType())
                                          {
                                              fail(asker, "that is a link: copy what it links to (link_to in a listing)");
                                              return;
                                          }
                                          if (!item->getPermissions().allowCopyBy(gAgent.getID(), gAgent.getGroupID()))
                                          {
                                              fail(asker, "it cannot be copied");
                                              return;
                                          }
                                          auto made = std::make_shared<LLUUID>();
                                          auto done = std::make_shared<bool>(false);
                                          LLPointer<LLInventoryCallback> cb = new LLBoostFuncInventoryCallback(
                                              [made, done](const LLUUID& new_id)
                                              {
                                                  *made = new_id;
                                                  *done = true;
                                              });
                                          copy_inventory_item(gAgent.getID(), item->getPermissions().getOwner(), item->getUUID(), to_id,
                                                              name, cb);
                                          waitFor(20.f, [done]() { return *done; },
                                                  [asker, made](bool)
                                                  {
                                                      if (made->isNull())
                                                      {
                                                          fail(asker, "the copy was not made in time");
                                                          return;
                                                      }
                                                      LLSD reply;
                                                      reply["item"] = *made;
                                                      reply["path"] = pathOf(*made);
                                                      answer(asker, reply);
                                                  });
                                      });
                    });
}

void doInvMove(const Asker& asker, const LLSD& request)
{
    const LLSD to = request["to"];
    findInInventory(asker, request["item"], "item",
                    [asker, to](const LLUUID& id, bool folder)
                    {
                        if (!inOwnInventory(id) || id == gInventory.getRootFolderID())
                        {
                            fail(asker, "only what is in your own inventory is moved");
                            return;
                        }
                        findOwnFolder(asker, to, "to",
                                      [asker, id, folder](const LLUUID& to_id)
                                      {
                                          const LLUUID trash = gInventory.findCategoryUUIDForType(LLFolderType::FT_TRASH);
                                          const bool to_trash = to_id == trash || gInventory.isObjectDescendentOf(to_id, trash);
                                          LLSD reply;
                                          if (folder)
                                          {
                                              LLViewerInventoryCategory* cat = gInventory.getCategory(id);
                                              if (!cat)
                                              {
                                                  fail(asker, "the folder is gone");
                                                  return;
                                              }
                                              if (LLFolderType::lookupIsProtectedType(cat->getPreferredType()))
                                              {
                                                  fail(asker, "that is one of the inventory's own folders: it stays where it is");
                                                  return;
                                              }
                                              if (to_id == id || gInventory.isObjectDescendentOf(to_id, id))
                                              {
                                                  fail(asker, "a folder does not go inside itself");
                                                  return;
                                              }
                                              if (to_trash && !get_is_category_removable(&gInventory, id))
                                              {
                                                  fail(asker, "it cannot be thrown away (something in it is worn?)");
                                                  return;
                                              }
                                              gInventory.changeCategoryParent(cat, to_id, false);
                                              cat = gInventory.getCategory(id);
                                              if (!cat || cat->getParentUUID() != to_id)
                                              {
                                                  fail(asker, "it was not moved: it is in a folder that is locked");
                                                  return;
                                              }
                                              reply["folder"] = id;
                                          }
                                          else
                                          {
                                              LLViewerInventoryItem* item = gInventory.getItem(id);
                                              if (!item)
                                              {
                                                  fail(asker, "the item is gone");
                                                  return;
                                              }
                                              if (to_trash && get_is_item_worn(id))
                                              {
                                                  fail(asker, "it is worn: take it off before throwing it away");
                                                  return;
                                              }
                                              gInventory.changeItemParent(item, to_id, false);
                                              item = gInventory.getItem(id);
                                              if (!item || item->getParentUUID() != to_id)
                                              {
                                                  fail(asker, "it was not moved: it is in a folder that is locked");
                                                  return;
                                              }
                                              reply["item"] = id;
                                          }
                                          reply["path"] = pathOf(id);
                                          answer(asker, reply);
                                      });
                    });
}

void doInvRename(const Asker& asker, const LLSD& request)
{
    std::string name = request["name"].asString();
    LLStringUtil::trim(name);
    if (name.empty() || name.size() > (size_t)DB_INV_ITEM_NAME_STR_LEN)
    {
        fail(asker, "name=NEW NAME (63 characters at most)");
        return;
    }
    findInInventory(asker, request["item"], "item",
                    [asker, name](const LLUUID& id, bool folder)
                    {
                        if (!inOwnInventory(id) || id == gInventory.getRootFolderID())
                        {
                            fail(asker, "only what is in your own inventory is renamed");
                            return;
                        }
                        if (folder)
                        {
                            if (!get_is_category_renameable(&gInventory, id))
                            {
                                fail(asker, "that folder cannot be renamed");
                                return;
                            }
                            rename_category(&gInventory, id, name);
                        }
                        else
                        {
                            LLViewerInventoryItem* item = gInventory.getItem(id);
                            if (!item || !item->isFinished())
                            {
                                fail(asker, "the item has not loaded yet");
                                return;
                            }
                            if (item->getName() != name)
                            {
                                LLSD updates;
                                updates["name"] = name;
                                update_inventory_item(id, updates, nullptr);
                            }
                        }
                        waitFor(15.f,
                                [id, name]()
                                {
                                    const LLInventoryObject* object = gInventory.getObject(id);
                                    return object && object->getName() == name;
                                },
                                [asker, id, folder](bool late)
                                {
                                    if (late)
                                    {
                                        fail(asker, "it was not renamed in time");
                                        return;
                                    }
                                    LLSD reply;
                                    reply[folder ? "folder" : "item"] = id;
                                    reply["path"] = pathOf(id);
                                    answer(asker, reply);
                                });
                    });
}

// Worn as the inventory's own Wear and Add wear it. `shape_only`: nothing but a shape will do.
void wearItem(const Asker& asker, const LLUUID& named, bool replace, bool shape_only)
{
    LLViewerInventoryItem* item = gInventory.getLinkedItem(named);
    if (!item)
    {
        fail(asker, "the item is gone");
        return;
    }
    const LLUUID id = item->getUUID();
    const LLAssetType::EType type = item->getType();
    const bool is_shape = type == LLAssetType::AT_BODYPART && item->getWearableType() == LLWearableType::WT_SHAPE;
    if (shape_only && !is_shape)
    {
        fail(asker, "that is not a shape");
        return;
    }
    if (type != LLAssetType::AT_CLOTHING && type != LLAssetType::AT_BODYPART && type != LLAssetType::AT_OBJECT)
    {
        fail(asker, "clothing, body parts and objects are worn; that is none of them");
        return;
    }
    if (!inOwnInventory(id))
    {
        fail(asker, "only what is in your own inventory is worn");
        return;
    }
    LLSD reply;
    reply["item"] = id;
    reply["worn"] = true;
    if (get_is_item_worn(id))
    {
        reply["was_worn"] = true;
        answer(asker, reply);
        return;
    }
    if (!get_can_item_be_worn(id))
    {
        fail(asker, "it cannot be worn where it is (in the trash?)");
        return;
    }
    if (type != LLAssetType::AT_OBJECT && !gAgentWearables.areWearablesLoaded())
    {
        fail(asker, "what is worn is not loaded yet");
        return;
    }
    if (is_shape)
    {
        // Sliders moved and not saved were moved on the shape that now comes off, and go with it.
        LLViewerWearable* worn = gAgentWearables.getViewerWearable(LLWearableType::WT_SHAPE, 0);
        if (worn && worn->isDirty())
        {
            worn->revertValues();
            reply["dropped_unsaved"] = true;
        }
        endShapeEdit();
    }
    LLAppearanceMgr::instance().wearItemOnAvatar(id, true, replace);
    waitFor(30.f,
            [id, type]()
            {
                return get_is_item_worn(id) && (type == LLAssetType::AT_OBJECT || gAgentWearables.areWearablesLoaded());
            },
            [asker, id, type, reply](bool late) mutable
            {
                if (late)
                {
                    fail(asker, "it was not worn in time");
                    return;
                }
                if (type == LLAssetType::AT_OBJECT && isAgentAvatarValid())
                {
                    if (LLViewerObject* object = gAgentAvatarp->getWornAttachment(id))
                    {
                        reply["object"] = object->getID();
                    }
                }
                answer(asker, reply);
            });
}

void doInvWear(const Asker& asker, const LLSD& request)
{
    const bool replace = request["replace"].asBoolean();
    findInInventory(asker, request["item"], "item",
                    [asker, replace](const LLUUID& id, bool folder)
                    {
                        if (folder)
                        {
                            fail(asker, "item is a folder: items are worn, one at a time");
                            return;
                        }
                        wearItem(asker, id, replace, false);
                    });
}

void doInvTakeOff(const Asker& asker, const LLSD& request)
{
    findInInventory(asker, request["item"], "item",
                    [asker](const LLUUID& named, bool folder)
                    {
                        LLViewerInventoryItem* item = folder ? nullptr : gInventory.getLinkedItem(named);
                        if (!item)
                        {
                            fail(asker, folder ? "item is a folder: items are taken off, one at a time" : "the item is gone");
                            return;
                        }
                        const LLUUID id = item->getUUID();
                        LLSD reply;
                        reply["item"] = id;
                        reply["worn"] = false;
                        if (!get_is_item_worn(id))
                        {
                            reply["was_worn"] = false;
                            answer(asker, reply);
                            return;
                        }
                        if (item->getType() == LLAssetType::AT_BODYPART)
                        {
                            fail(asker, "a body part is not taken off: wear another in its place");
                            return;
                        }
                        LLAppearanceMgr::instance().removeItemFromAvatar(id);
                        waitFor(20.f, [id]() { return !get_is_item_worn(id); },
                                [asker, reply](bool late)
                                {
                                    if (late)
                                    {
                                        fail(asker, "it was not taken off in time");
                                        return;
                                    }
                                    answer(asker, reply);
                                });
                    });
}

//-------------------------------------------------------------------------------------------------
// The shape's own requests.

void doShapeSet(const Asker& asker, const LLSD& request)
{
    std::string why;
    LLViewerWearable* shape = wornShape(why);
    if (!shape)
    {
        fail(asker, why);
        return;
    }
    if (!gAgentWearables.isWearableModifiable(LLWearableType::WT_SHAPE, 0))
    {
        fail(asker, "the worn shape cannot be modified (shape_new makes and wears one that can)");
        return;
    }
    const LLSD& wanted = request["sliders"];
    if (!wanted.isMap() || wanted.size() == 0)
    {
        fail(asker, "sliders={\"name or id\": 0..100, ...}");
        return;
    }
    const bool as_weights = request["weights"].asBoolean();
    const std::vector<LLViewerVisualParam*> sliders = shapeSliders(shape);
    // All of them found and in range before any is moved.
    std::vector<std::pair<S32, F32>> moves;
    for (LLSD::map_const_iterator it = wanted.beginMap(); it != wanted.endMap(); ++it)
    {
        LLViewerVisualParam* param = findSlider(sliders, it->first, why);
        if (!param)
        {
            fail(asker, why);
            return;
        }
        if (!it->second.isReal() && !it->second.isInteger())
        {
            fail(asker, "'" + it->first + "' wants a number");
            return;
        }
        const F32 value = (F32)it->second.asReal();
        const F32 low = param->getMinWeight(), high = param->getMaxWeight();
        const F32 weight = as_weights ? value : low + (high - low) * value / 100.f;
        const F32 slack = (high - low) * 0.0005f;
        if (weight < low - slack || weight > high + slack)
        {
            fail(asker, as_weights ? llformat("'%s' goes from %g to %g", it->first.c_str(), low, high)
                                   : "'" + it->first + "' goes from 0 to 100");
            return;
        }
        moves.emplace_back(param->getID(), llclamp(weight, low, high));
    }
    const std::string save_as = request["save_as"].asString();
    const bool save = request["save"].asBoolean();
    auto apply = [asker, moves, save, save_as](const LLUUID& folder)
    {
        std::string gone;
        LLViewerWearable* shape = wornShape(gone);
        if (!shape)
        {
            fail(asker, gone);
            return;
        }
        // As the editor's sliders do it.
        beginShapeEdit();
        for (const auto& move : moves)
        {
            shape->setVisualParamWeight(move.first, move.second, false);
        }
        shape->writeToAvatar(gAgentAvatarp);
        gAgentAvatarp->updateVisualParams();
        refreshShapeEditor();

        LLSD reply;
        LLSD set = LLSD::emptyArray();
        for (const auto& move : moves)
        {
            if (LLVisualParam* param = shape->getVisualParam(move.first))
            {
                set.append(sliderOf(static_cast<LLViewerVisualParam*>(param)));
            }
        }
        reply["set"] = set;
        if (save || !save_as.empty())
        {
            saveShape(asker, save_as, folder, reply);
            return;
        }
        reply["item"] = shape->getItemID();
        reply["unsaved"] = shape->isDirty();
        if (!shape->isDirty())
        {
            endShapeEdit(); // Back where it was saved: nothing to hold.
        }
        answer(asker, reply);
    };
    if (!save_as.empty() && request.has("folder"))
    {
        findOwnFolder(asker, request["folder"], "folder", apply);
    }
    else
    {
        apply(LLUUID::null);
    }
}

void doShapeSave(const Asker& asker, const LLSD& request)
{
    const std::string as_name = request["as"].asString();
    if (!as_name.empty() && request.has("folder"))
    {
        findOwnFolder(asker, request["folder"], "folder",
                      [asker, as_name](const LLUUID& folder) { saveShape(asker, as_name, folder, LLSD()); });
    }
    else
    {
        saveShape(asker, as_name, LLUUID::null, LLSD());
    }
}

void doShapeRevert(const Asker& asker, const LLSD&)
{
    std::string why;
    LLViewerWearable* shape = wornShape(why);
    if (!shape)
    {
        fail(asker, why);
        return;
    }
    LLSD reply;
    reply["item"] = shape->getItemID();
    reply["reverted"] = shape->isDirty();
    if (shape->isDirty())
    {
        // As the editor's Undo Changes.
        shape->revertValues();
        gAgentAvatarp->wearableUpdated(LLWearableType::WT_SHAPE, false);
        shape->writeToAvatar(gAgentAvatarp);
        gAgentAvatarp->updateVisualParams();
        refreshShapeEditor();
    }
    endShapeEdit();
    reply["unsaved"] = false;
    answer(asker, reply);
}

void doShapeWear(const Asker& asker, const LLSD& request)
{
    findInInventory(asker, request["item"], "item",
                    [asker](const LLUUID& id, bool folder)
                    {
                        if (folder)
                        {
                            fail(asker, "item is a folder, not a shape");
                            return;
                        }
                        wearItem(asker, id, true, true);
                    });
}

// A new shape, the viewer's default one, made and worn: for when the worn one cannot be modified
// or copied.
void doShapeNew(const Asker& asker, const LLSD& request)
{
    std::string name = request["name"].asString();
    LLStringUtil::trim(name);
    if (name.empty() || name.size() > (size_t)DB_INV_ITEM_NAME_STR_LEN)
    {
        fail(asker, "name=NAME for the new shape (63 characters at most)");
        return;
    }
    auto make = [asker, name](const LLUUID& folder)
    {
        auto made = std::make_shared<LLUUID>();
        auto done = std::make_shared<bool>(false);
        // A null folder is the inventory's own Body Parts.
        LLAgentWearables::createWearable(LLWearableType::WT_SHAPE, false, folder,
                                         [made, done](const LLUUID& id)
                                         {
                                             *made = id;
                                             *done = true;
                                         });
        waitFor(20.f, [done]() { return *done; },
                [asker, name, made](bool)
                {
                    if (made->isNull())
                    {
                        fail(asker, "the shape was not made in time");
                        return;
                    }
                    LLSD updates;
                    updates["name"] = name;
                    update_inventory_item(*made, updates, nullptr);
                    wearItem(asker, *made, true, true);
                });
    };
    if (request.has("folder"))
    {
        findOwnFolder(asker, request["folder"], "folder", make);
    }
    else
    {
        make(LLUUID::null);
    }
}

void dispatch(U32 client, const std::string& line)
{
    Asker asker;
    asker.client = client;
    boost::system::error_code error;
    boost::json::value parsed = boost::json::parse(line, error);
    if (error || !parsed.is_object())
    {
        fail(asker, "not a JSON object: " + line.substr(0, 80));
        return;
    }
    LLSD request = LlsdFromJson(parsed);
    asker.id = request["id"];
    const std::string command = request["cmd"].asString();
    if (LLStartUp::getStartupState() < STATE_STARTED || !gAgent.getRegion() || !isAgentAvatarValid())
    {
        fail(asker, "not logged in yet");
        return;
    }
    static const std::map<std::string, std::function<void(const Asker&, const LLSD&)>> commands = {
        { "status", doStatus },
        { "objects", doObjects },
        { "contents", doContents },
        { "read", doRead },
        { "write", doWrite },
        { "reset", [](const Asker& a, const LLSD& r) { doScriptState(a, r, true); } },
        { "set_running", [](const Asker& a, const LLSD& r) { doScriptState(a, r, false); } },
        { "events", doEvents },
        { "say", doSay },
        { "touch", doTouch },
        { "dialog_reply", doDialogReply },
        { "rez", doRez },
        { "attach", doAttach },
        { "detach", [](const Asker& a, const LLSD& r) { doRemove(a, r, false); } },
        { "take", [](const Asker& a, const LLSD& r) { doRemove(a, r, true); } },
        { "room", doRoom },
        { "place", doPlace },
        { "pick", doPick },
        { "ui_click", doUIClick },
        { "ui_drag", doUIDrag },
        { "edit", doEdit },
        { "link", doLink },
        { "name", doName },
        { "dump_ui", doDumpUI },
        { "snapshot", doSnapshot },
        { "local_mesh", doLocalMesh },
        { "fit", doFit },
        { "probe", doProbe },
        { "local_texture", doLocalTexture },
        { "local_anim", doLocalAnim },
        { "upload", doUpload },
        { "hud_faces", doHudFaces },
        { "shape", doShape },
        { "shape_set", doShapeSet },
        { "shape_save", doShapeSave },
        { "shape_revert", doShapeRevert },
        { "shape_wear", doShapeWear },
        { "shape_new", doShapeNew },
        { "inv_list", doInvList },
        { "inv_find", doInvFind },
        { "inv_mkdir", doInvMkdir },
        { "inv_copy", doInvCopy },
        { "inv_move", doInvMove },
        { "inv_rename", doInvRename },
        { "inv_wear", doInvWear },
        { "inv_takeoff", doInvTakeOff },
    };
    auto found = commands.find(command);
    if (found == commands.end())
    {
        fail(asker, "no command '" + command + "'");
        return;
    }
    found->second(asker, request);
}

//-------------------------------------------------------------------------------------------------
// The socket.

#if SPATIWORLD_BRIDGE_SOCKET

std::string socketPath()
{
    std::string dir;
    const char* runtime = getenv("XDG_RUNTIME_DIR");
    if (runtime && runtime[0])
    {
        dir = std::string(runtime) + "/spatiworld";
    }
    else
    {
        dir = gDirUtilp->getOSUserAppDir() + "/run";
    }
    mkdir(dir.c_str(), 0700);
    chmod(dir.c_str(), 0700);
    return dir + "/bridge.sock";
}

void nonBlocking(int fd)
{
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

bool openSocket()
{
    const std::string path = socketPath();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path))
    {
        LL_WARNS("SpatiWorldBridge") << "socket path too long: " << path << LL_ENDL;
        return false;
    }
    strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    // Another SpatiWorld already answering there: leave it be.
    int probe = socket(AF_UNIX, SOCK_STREAM, 0);
    if (probe >= 0)
    {
        bool taken = connect(probe, (sockaddr*)&address, sizeof(address)) == 0;
        close(probe);
        if (taken)
        {
            LL_WARNS("SpatiWorldBridge") << "another viewer already has " << path << LL_ENDL;
            return false;
        }
    }
    unlink(path.c_str());
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return false;
    }
    mode_t mask = umask(0077);
    bool bound = bind(fd, (sockaddr*)&address, sizeof(address)) == 0;
    umask(mask);
    if (!bound || listen(fd, 4) != 0)
    {
        LL_WARNS("SpatiWorldBridge") << "cannot listen on " << path << ": " << strerror(errno) << LL_ENDL;
        close(fd);
        return false;
    }
    chmod(path.c_str(), 0600);
    nonBlocking(fd);
    sListenFd = fd;
    LL_INFOS("SpatiWorldBridge") << "listening on " << path << LL_ENDL;
    return true;
}

//-------------------------------------------------------------------------------------------------
// The network door: the same requests over TCP, for a coding tool on another machine. Shut unless
// SpatiWorldBridgeTcpPort is set. Where it listens, who may come and the token they must give are
// settings, not written here:
//   SpatiWorldBridgeTcpListen   this computer's addresses to listen on ("127.0.0.1" unless set). An
//                               address, or a range ("100.64.0.0/10"): every address this computer
//                               has in it.
//   SpatiWorldBridgeTcpCallers  the addresses or ranges a caller may come from ("127.0.0.0/8").
//   SpatiWorldBridgeTcpToken    the token every caller must give. One is always needed when the
//                               door listens on anything but the loopback address: if none is set
//                               then, one is made at random and kept in the settings.
// A connection either speaks the socket's own lines, or HTTP: POST with Content-Type:
// application/json, the request as the body, the answer as the response.
//
// A web page in a browser that can reach the port must not be able to speak here: a request that
// carries an Origin, or whose type is not application/json (what a page may send without asking
// first), is refused, and nothing here answers a browser's asking.

std::vector<int> sNetFds;
S32 sNetPort = 0;
std::set<U32> sNetClients;
// What the door was opened with (port, addresses, callers, token), to see a setting change.
std::string sNetOpenedWith;
// The token a caller must give; empty: none is asked (loopback only, and none set).
std::string sNetToken;

// An address or a range of them: "192.0.2.7", "192.0.2.0/24".
struct NetRange
{
    U32 base = 0;
    U32 mask = 0xffffffff;
    bool holds(const in_addr& address) const { return (ntohl(address.s_addr) & mask) == base; }
    bool single() const { return mask == 0xffffffff; }
    bool loopbackOnly() const { return (base >> 24) == 127 && (mask & 0xff000000) == 0xff000000; }
};

// A setting's list of addresses and ranges, separated by commas or spaces. What cannot be read is
// said in the log and left out: it never widens the list.
std::vector<NetRange> netRanges(const std::string& setting, const char* name)
{
    std::vector<NetRange> ranges;
    std::string list = setting;
    std::replace(list.begin(), list.end(), ',', ' ');
    std::istringstream words(list);
    std::string word;
    while (words >> word)
    {
        std::string address = word;
        long bits = 32;
        const size_t slash = word.find('/');
        if (slash != std::string::npos)
        {
            address = word.substr(0, slash);
            char* end = nullptr;
            bits = strtol(word.c_str() + slash + 1, &end, 10);
            if (end == word.c_str() + slash + 1 || *end || bits < 0 || bits > 32)
            {
                LL_WARNS("SpatiWorldBridge") << name << ": cannot read " << word << LL_ENDL;
                continue;
            }
        }
        in_addr parsed{};
        if (inet_pton(AF_INET, address.c_str(), &parsed) != 1)
        {
            LL_WARNS("SpatiWorldBridge") << name << ": cannot read " << word << LL_ENDL;
            continue;
        }
        NetRange range;
        range.mask = bits == 0 ? 0 : (0xffffffffu << (32 - bits));
        range.base = ntohl(parsed.s_addr) & range.mask;
        ranges.push_back(range);
    }
    return ranges;
}

std::vector<NetRange> sNetCallers;

bool allowedCaller(const in_addr& address)
{
    for (const NetRange& range : sNetCallers)
    {
        if (range.holds(address))
        {
            return true;
        }
    }
    return false;
}

// Whether two tokens are the same, in a time that does not tell how much of one was right.
bool sameToken(const std::string& given, const std::string& wanted)
{
    unsigned char differ = given.size() == wanted.size() ? 0 : 1;
    for (size_t i = 0; i < wanted.size(); ++i)
    {
        const unsigned char g = i < given.size() ? (unsigned char)given[i] : 0;
        differ |= (unsigned char)(g ^ (unsigned char)wanted[i]);
    }
    return differ == 0 && !wanted.empty();
}

// A new token: 32 bytes from the system's random source, as 64 hex digits. Empty if there are none.
std::string newToken()
{
    unsigned char bytes[32];
    size_t got = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0)
    {
        while (got < sizeof(bytes))
        {
            ssize_t n = read(fd, bytes + got, sizeof(bytes) - got);
            if (n <= 0)
            {
                if (n < 0 && errno == EINTR)
                {
                    continue;
                }
                break;
            }
            got += (size_t)n;
        }
        close(fd);
    }
    if (got != sizeof(bytes))
    {
        return std::string();
    }
    static const char digits[] = "0123456789abcdef";
    std::string token;
    for (unsigned char byte : bytes)
    {
        token += digits[byte >> 4];
        token += digits[byte & 15];
    }
    return token;
}

void closeNet()
{
    for (int fd : sNetFds)
    {
        close(fd);
    }
    if (!sNetFds.empty())
    {
        LL_INFOS("SpatiWorldBridge") << "network door closed" << LL_ENDL;
    }
    sNetFds.clear();
    for (U32 id : sNetClients)
    {
        auto it = sClients.find(id);
        if (it != sClients.end())
        {
            close(it->second.fd);
            sClients.erase(it);
        }
    }
    sNetClients.clear();
    sNetPort = 0;
    sNetToken.clear();
    sNetCallers.clear();
}

void openNet(S32 port, const std::string& listen_on, const std::string& callers, const std::string& token)
{
    sNetPort = port;
    sNetToken = token;
    sNetCallers = netRanges(callers, "SpatiWorldBridgeTcpCallers");
    const std::vector<NetRange> wanted = netRanges(listen_on, "SpatiWorldBridgeTcpListen");
    std::vector<in_addr> addresses;
    auto add = [&addresses](const in_addr& address)
    {
        for (const in_addr& have : addresses)
        {
            if (have.s_addr == address.s_addr)
            {
                return;
            }
        }
        addresses.push_back(address);
    };
    ifaddrs* list = nullptr;
    const bool listed = getifaddrs(&list) == 0;
    for (const NetRange& range : wanted)
    {
        if (range.single())
        {
            in_addr address{};
            address.s_addr = htonl(range.base);
            add(address);
            continue;
        }
        for (ifaddrs* each = listed ? list : nullptr; each; each = each->ifa_next)
        {
            if (each->ifa_addr && each->ifa_addr->sa_family == AF_INET)
            {
                const in_addr address = ((sockaddr_in*)each->ifa_addr)->sin_addr;
                if (range.holds(address))
                {
                    add(address);
                }
            }
        }
    }
    if (listed)
    {
        freeifaddrs(list);
    }
    for (const in_addr& address : addresses)
    {
        char text[INET_ADDRSTRLEN] = "";
        inet_ntop(AF_INET, &address, text, sizeof(text));
        if ((ntohl(address.s_addr) >> 24) != 127 && sNetToken.empty())
        {
            // Never reached: a token is made before the door is opened beyond loopback. Kept so
            // that no change above can open it there without one.
            LL_WARNS("SpatiWorldBridge") << "not listening on " << text << ": no token" << LL_ENDL;
            continue;
        }
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
        {
            continue;
        }
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in where{};
        where.sin_family = AF_INET;
        where.sin_port = htons((U16)port);
        where.sin_addr = address;
        if (bind(fd, (sockaddr*)&where, sizeof(where)) != 0 || listen(fd, 4) != 0)
        {
            LL_WARNS("SpatiWorldBridge") << "cannot listen on " << text << ":" << port << ": " << strerror(errno) << LL_ENDL;
            close(fd);
            continue;
        }
        nonBlocking(fd);
        sNetFds.push_back(fd);
        LL_INFOS("SpatiWorldBridge") << "network door: listening on " << text << ":" << port
                                     << (sNetToken.empty() ? ", no token asked" : ", token asked") << LL_ENDL;
    }
}

void acceptNet()
{
    for (int listening : sNetFds)
    {
        for (;;)
        {
            sockaddr_in from{};
            socklen_t size = sizeof(from);
            int fd = accept(listening, (sockaddr*)&from, &size);
            if (fd < 0)
            {
                break;
            }
            if (from.sin_family != AF_INET || !allowedCaller(from.sin_addr))
            {
                close(fd);
                continue;
            }
            nonBlocking(fd);
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            sNetClients.insert(sNextClient);
            Client& client = sClients[sNextClient++];
            client.fd = fd;
            client.locked = !sNetToken.empty();
        }
    }
}

// A caller that speaks lines gives the token in its first line, {"token": "..."}; the line may be
// a request as well. True: the line is to be answered as a request.
bool unlockLine(Client& client, const std::string& line)
{
    boost::system::error_code error;
    boost::json::value parsed = boost::json::parse(line, error);
    std::string given;
    bool request = false;
    if (!error && parsed.is_object())
    {
        const boost::json::object& object = parsed.as_object();
        auto token = object.find("token");
        if (token != object.end() && token->value().is_string())
        {
            given = std::string(token->value().as_string().c_str());
        }
        request = object.find("cmd") != object.end();
    }
    if (!sameToken(given, sNetToken))
    {
        client.out += "{\"ok\":false,\"error\":\"the token is needed first: {\\\"token\\\": \\\"...\\\"} (tools/claude-bridge/README.md)\"}\n";
        client.leaving = true;
        return false;
    }
    client.locked = false;
    if (!request)
    {
        client.out += "{\"ok\":true}\n";
    }
    return request;
}

// A header's value, by its lower-case name; empty if it is not there.
std::string httpHeader(const std::string& head, const std::string& name)
{
    size_t at = 0;
    while (at < head.size())
    {
        size_t end = head.find("\r\n", at);
        if (end == std::string::npos)
        {
            end = head.size();
        }
        const std::string line = head.substr(at, end - at);
        const size_t colon = line.find(':');
        if (colon != std::string::npos)
        {
            std::string key = line.substr(0, colon);
            LLStringUtil::toLower(key);
            if (key == name)
            {
                std::string value = line.substr(colon + 1);
                LLStringUtil::trim(value);
                return value.empty() ? std::string(" ") : value;
            }
        }
        at = end + 2;
    }
    return std::string();
}

// What an HTTP connection has sent so far: a whole request is taken out as the one line it
// carries, and anything this door does not take is answered and the connection let go.
bool httpRequest(Client& client, std::string& line)
{
    if (client.leaving)
    {
        client.in.clear();
        return false;
    }
    const size_t head_end = client.in.find("\r\n\r\n");
    if (head_end == std::string::npos)
    {
        return false;
    }
    const std::string head = client.in.substr(0, head_end);
    auto refuse = [&client](const char* status, const char* why)
    {
        client.out += httpResponse(status, std::string("{\"ok\":false,\"error\":\"") + why + "\"}\n");
        client.leaving = true;
        client.in.clear();
        return false;
    };
    if (head.compare(0, 5, "POST ") != 0)
    {
        return refuse("405 Method Not Allowed", "POST a request as JSON; see tools/claude-bridge/README.md");
    }
    if (!httpHeader(head, "origin").empty())
    {
        return refuse("403 Forbidden", "not from a web page");
    }
    if (client.locked)
    {
        // "Authorization: Bearer TOKEN".
        std::string given = httpHeader(head, "authorization");
        if (given.size() > 7 && LLStringUtil::compareInsensitive(given.substr(0, 7), "bearer ") == 0)
        {
            given = given.substr(7);
            LLStringUtil::trim(given);
        }
        else
        {
            given.clear();
        }
        if (!sameToken(given, sNetToken))
        {
            return refuse("401 Unauthorized", "Authorization: Bearer and the token are needed");
        }
        client.locked = false;
    }
    std::string type = httpHeader(head, "content-type");
    LLStringUtil::toLower(type);
    if (type.compare(0, 16, "application/json") != 0)
    {
        return refuse("415 Unsupported Media Type", "Content-Type must be application/json");
    }
    const size_t length = (size_t)strtoull(httpHeader(head, "content-length").c_str(), nullptr, 10);
    if (length == 0 || length > MAX_LINE)
    {
        return refuse("400 Bad Request", "a Content-Length and a body are needed");
    }
    if (client.in.size() < head_end + 4 + length)
    {
        return false;
    }
    line = client.in.substr(head_end + 4, length);
    client.in.clear();
    return true;
}

void closeSocket()
{
    closeNet();
    for (auto& client : sClients)
    {
        close(client.second.fd);
    }
    sClients.clear();
    if (sListenFd >= 0)
    {
        close(sListenFd);
        sListenFd = -1;
        unlink(socketPath().c_str());
        LL_INFOS("SpatiWorldBridge") << "closed" << LL_ENDL;
    }
}

void pollSocket()
{
    for (;;)
    {
        int fd = accept(sListenFd, nullptr, nullptr);
        if (fd < 0)
        {
            break;
        }
        nonBlocking(fd);
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        sClients[sNextClient++].fd = fd;
    }
    acceptNet();
    std::vector<U32> gone;
    std::vector<std::pair<U32, std::string>> lines;
    for (auto& entry : sClients)
    {
        Client& client = entry.second;
        char buffer[65536];
        for (;;)
        {
            ssize_t n = recv(client.fd, buffer, sizeof(buffer), 0);
            if (n > 0)
            {
                client.in.append(buffer, n);
                continue;
            }
            if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
            {
                gone.push_back(entry.first);
            }
            break;
        }
        if (!client.http && sNetClients.count(entry.first) && client.in.size() >= 5
            && (client.in.compare(0, 5, "POST ") == 0 || client.in.compare(0, 4, "GET ") == 0
                || client.in.compare(0, 5, "HEAD ") == 0 || client.in.compare(0, 8, "OPTIONS ") == 0
                || client.in.compare(0, 4, "PUT ") == 0))
        {
            client.http = true;
        }
        if (client.http)
        {
            std::string line;
            if (httpRequest(client, line))
            {
                lines.emplace_back(entry.first, line);
            }
            if (client.in.size() > MAX_LINE)
            {
                gone.push_back(entry.first);
            }
            continue;
        }
        size_t start = 0, end;
        while ((end = client.in.find('\n', start)) != std::string::npos)
        {
            if (client.leaving)
            {
                start = client.in.size();
                break;
            }
            if (end > start)
            {
                const std::string line = client.in.substr(start, end - start);
                if (!client.locked || unlockLine(client, line))
                {
                    lines.emplace_back(entry.first, line);
                }
            }
            start = end + 1;
        }
        client.in.erase(0, start);
        if (client.in.size() > MAX_LINE)
        {
            gone.push_back(entry.first);
        }
    }
    for (const auto& line : lines)
    {
        dispatch(line.first, line.second);
    }
    runWaits();
    for (auto& entry : sClients)
    {
        Client& client = entry.second;
        while (!client.out.empty())
        {
#ifdef MSG_NOSIGNAL
            ssize_t n = send(client.fd, client.out.data(), client.out.size(), MSG_NOSIGNAL);
#else
            ssize_t n = send(client.fd, client.out.data(), client.out.size(), 0);
#endif
            if (n > 0)
            {
                client.out.erase(0, n);
                continue;
            }
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            {
                gone.push_back(entry.first);
            }
            break;
        }
        if (client.leaving && client.out.empty())
        {
            shutdown(client.fd, SHUT_WR);
            gone.push_back(entry.first);
        }
    }
    for (U32 id : gone)
    {
        auto it = sClients.find(id);
        if (it != sClients.end())
        {
            close(it->second.fd);
            sClients.erase(it);
        }
        sNetClients.erase(id);
    }
}

#endif // SPATIWORLD_BRIDGE_SOCKET

void idle(void*)
{
#if SPATIWORLD_BRIDGE_SOCKET
    static LLCachedControl<bool> enabled(gSavedSettings, "SpatiWorldBridge", false);
    if (enabled && sListenFd < 0 && now() >= sNextOpenTry)
    {
        if (!openSocket())
        {
            sNextOpenTry = now() + 10.0;
        }
    }
    else if (!enabled && sListenFd >= 0)
    {
        closeSocket();
        sWaits.clear();
    }
    static LLCachedControl<S32> net_port(gSavedSettings, "SpatiWorldBridgeTcpPort", 0);
    static LLCachedControl<std::string> net_listen(gSavedSettings, "SpatiWorldBridgeTcpListen", "127.0.0.1");
    static LLCachedControl<std::string> net_callers(gSavedSettings, "SpatiWorldBridgeTcpCallers", "127.0.0.0/8");
    static LLCachedControl<std::string> net_token(gSavedSettings, "SpatiWorldBridgeTcpToken", "");
    const S32 wanted = (sListenFd >= 0 && net_port > 0 && net_port < 65536) ? (S32)net_port : 0;
    std::string opened_with;
    if (wanted)
    {
        opened_with = llformat("%d\n", wanted) + net_listen() + "\n" + net_callers() + "\n" + net_token();
    }
    if (opened_with != sNetOpenedWith)
    {
        closeNet();
        sNetOpenedWith = opened_with;
        if (wanted)
        {
            std::string token = net_token;
            LLStringUtil::trim(token);
            bool beyond_loopback = false;
            for (const NetRange& range : netRanges(net_listen, "SpatiWorldBridgeTcpListen"))
            {
                beyond_loopback = beyond_loopback || !range.loopbackOnly();
            }
            if (beyond_loopback && token.empty())
            {
                // Open to more than this computer: never without a token. One is made, and written
                // to the settings file now, so that it is there to be read and is the same next time.
                token = newToken();
                if (token.empty())
                {
                    LL_WARNS("SpatiWorldBridge") << "network door: no token could be made; not opened" << LL_ENDL;
                }
                else
                {
                    gSavedSettings.setString("SpatiWorldBridgeTcpToken", token);
                    gSavedSettings.saveToFile(gSavedSettings.getString("ClientSettingsFile"), true);
                    sNetOpenedWith = llformat("%d\n", wanted) + net_listen() + "\n" + net_callers() + "\n" + token;
                    LL_INFOS("SpatiWorldBridge") << "network door: a token was made; it is the setting SpatiWorldBridgeTcpToken" << LL_ENDL;
                }
            }
            if (!token.empty())
            {
                // The settings file holds a secret: it is for its user alone to read.
                chmod(gSavedSettings.getString("ClientSettingsFile").c_str(), S_IRUSR | S_IWUSR);
            }
            if (!beyond_loopback || !token.empty())
            {
                openNet(wanted, net_listen, net_callers, token);
            }
        }
    }
    if (sListenFd >= 0)
    {
        noteFrame();
        pollSocket();
    }
#endif
}

} // namespace

//-------------------------------------------------------------------------------------------------

void SpatiWorldBridge::start()
{
    static bool started = false;
    if (!started)
    {
        started = true;
        gIdleCallbacks.addFunction(&idle, nullptr);
    }
}

void SpatiWorldBridge::heardChat(const LLUUID& from_id, const LLUUID& owner_id, U8 source_type, U8 chat_type,
                                 const std::string& from_name, const std::string& text)
{
    if (sListenFd < 0 || source_type != CHAT_SOURCE_OBJECT || owner_id != gAgent.getID())
    {
        return;
    }
    if (chat_type == CHAT_TYPE_START || chat_type == CHAT_TYPE_STOP)
    {
        return;
    }
    static const std::map<U8, const char*> kinds = {
        { CHAT_TYPE_WHISPER, "whisper" }, { CHAT_TYPE_NORMAL, "say" },   { CHAT_TYPE_SHOUT, "shout" },
        { CHAT_TYPE_DEBUG_MSG, "debug" }, { CHAT_TYPE_REGION, "region" }, { CHAT_TYPE_OWNER, "owner" },
        { CHAT_TYPE_DIRECT, "direct" },
    };
    auto kind = kinds.find(chat_type);
    LLSD event;
    event["kind"] = kind != kinds.end() ? kind->second : "chat";
    event["object"] = from_id;
    event["name"] = from_name;
    event["text"] = text;
    keepEvent(event);
}

void SpatiWorldBridge::heardDialog(const LLUUID& object_id, const LLUUID& owner_id, const std::string& object_name,
                                   const std::string& message, S32 channel, const LLSD& buttons)
{
    if (sListenFd < 0 || owner_id != gAgent.getID())
    {
        return;
    }
    LLSD event;
    event["kind"] = "dialog";
    event["object"] = object_id;
    event["name"] = object_name;
    event["text"] = message;
    event["channel"] = channel;
    event["buttons"] = buttons;
    keepEvent(event);
}

void SpatiWorldBridge::heardObjectName(const LLUUID& id, const std::string& name)
{
    sNames[id] = { name, now() };
}

void SpatiWorldBridge::heardScriptRunning(const LLUUID& object_id, const LLUUID& item_id, bool running, bool mono)
{
    Running& state = sRunning[{ object_id, item_id }];
    state.running = running;
    state.mono = mono;
    state.serial = ++sRunningSerial;
}
