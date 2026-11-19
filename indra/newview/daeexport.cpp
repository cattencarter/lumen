/**
 * @file daeexport.cpp
 * @brief A system which allows saving in-world objects to Collada .DAE files for offline texturizing/shading.
 * @authors Latif Khalifa, Cinder Biscuits
 *
 * $LicenseInfo:firstyear=2013&license=LGPLV2.1$
 * Copyright (C) 2013 Latif Khalifa
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General
 * Public License along with this library; if not, write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301 USA
 */
#include "llviewerprecompiledheaders.h"

#include "daeexport.h"

//colladadom includes
#ifdef __GNUC__
#pragma GCC diagnostic ignored "-Woverloaded-virtual"
#endif

#include "dae.h"
#include "dom/domAsset.h"
#include "dom/domCOLLADA.h"
#include "dom/domController.h"
#include "dom/domEffect.h"
#include "dom/domGeometry.h"
#include "dom/domMatrix.h"
// <Lumen> Creator export: skin controllers and the skeleton
#include "dom/domFloat_array.h"
#include "dom/domName_array.h"
#include "dom/domSkin.h"
#include "glm/mat3x3.hpp"
#include "glm/mat4x4.hpp"
#include "glm/gtc/type_ptr.hpp"
#include "lljoint.h"
#include "llmeshrepository.h"
#include "llprimitive.h"
#include "llvoavatarself.h"
#include "llvolumemgr.h"
#include "llvovolume.h"
// </Lumen>

// llimage includes
#include "llimagej2c.h"
#include "llimagepng.h"
#include "llimagetga.h"

// llui includes
#include "lltexturectrl.h"

// newview includes
#include "llagent.h"
#include "llappviewer.h"
#include "llcallbacklist.h"
#include "llfilepicker.h"
#include "llnotificationsutil.h"
#include "llselectmgr.h"
#include "lltexturecache.h"
#include "llversioninfo.h"
#include "llviewercontrol.h"
#include "llviewermenufile.h"
#include "llviewernetwork.h"
#include "llviewertexturelist.h"
#include "fsexportperms.h"

static constexpr F32 TEXTURE_DOWNLOAD_TIMEOUT = 60.f;

// *FIXME: Don't hard code these and allow the floater to resize. Right now, I'm too lazy. <FS:CR>
static constexpr S32 EXPANDED_WIDTH = 500;
static constexpr S32 COLLAPSED_WIDTH = 250;

namespace DAEExportUtil
{
    static const LLUUID LL_TEXTURE_TRANSPARENT = LLUUID("8dcd4a48-2d37-4909-9f78-f7a9eb4ef903");
    static const LLUUID LL_TEXTURE_BLANK = LLUUID("5748decc-f629-461c-9a36-a35a221fe21f");

    static const std::string image_format_ext[] = { "tga", "png", "j2c" };
    enum image_format_type
    {
        ft_tga,
        ft_png,
        ft_j2c
    };
}

// <Lumen> Creator export
namespace
{
    // How long the floater waits for every mesh's LODs and skin before it saves what it has.
    constexpr F32 LOD_TIMEOUT = 60.f;

    // A Collada matrix is written row by row for column vectors; glm stores column by column.
    template <typename LIST>
    void appendMatrix(LIST& list, const glm::mat4& m)
    {
        for (int row = 0; row < 4; ++row)
        {
            for (int col = 0; col < 4; ++col)
            {
                list.append(m[col][row]);
            }
        }
    }

    // An LLMatrix4a (row vectors) read as glm (column vectors): the same sixteen floats.
    glm::mat4 toGlm(const LLMatrix4a& m)
    {
        return glm::make_mat4(m.getF32ptr());
    }

    // A name fit for a Collada id or name: letters, digits, '_', '-' and '.', not starting
    // with a digit, '-' or '.'.
    std::string colladaName(const std::string& in, const std::string& fallback)
    {
        std::string out;
        for (unsigned char c : in)
        {
            out += (isalnum(c) || c == '_' || c == '-' || c == '.') ? (char)c : '_';
        }
        if (out.empty())
        {
            return fallback;
        }
        if (!(isalpha((unsigned char)out[0]) || out[0] == '_'))
        {
            out = "_" + out;
        }
        return out;
    }

    // The skeleton's own name for a joint the mesh names, aliases followed.
    std::string canonicalJoint(const std::string& name)
    {
        if (isAgentAvatarValid())
        {
            if (LLJoint* joint = gAgentAvatarp->getJoint(name))
            {
                return joint->getName();
            }
        }
        return name;
    }

    // Faces to read: the volume's, never more than the object has texture entries for.
    S32 faceCount(const LLVolume* volume, const LLViewerObject* obj)
    {
        return volume ? llmin(volume->getNumVolumeFaces(), (S32)obj->getNumTEs()) : 0;
    }

    // "body.dae" -> "body_LOD2.dae", as the uploader looks for them.
    std::string lodFilename(const std::string& filename, S32 lod)
    {
        const std::string suffix = llformat("_LOD%d", lod);
        const size_t len = filename.size();
        std::string ext = len > 4 ? filename.substr(len - 4) : std::string();
        LLStringUtil::toLower(ext);
        if (ext == ".dae")
        {
            return filename.substr(0, len - 4) + suffix + filename.substr(len - 4);
        }
        return filename + suffix + ".dae";
    }
}
// </Lumen>


ColladaExportFloater::ColladaExportFloater(const LLSD& key)
: LLFloater(key),
  mCurrentObjectID(LLUUID::null),
  mDirty(true)
{
    mCommitCallbackRegistrar.add("ColladaExport.TextureExport", boost::bind(&ColladaExportFloater::onTextureExportCheck, this));
    // <Lumen> Creator export: the LODs to load change with the box
    mCommitCallbackRegistrar.add("ColladaExport.LowerLODs", [this](LLUICtrl*, const LLSD&)
    {
        releaseMeshLODs();
        requestMeshLODs();
        updateUI();
    });
    // </Lumen>
}

//virtual
ColladaExportFloater::~ColladaExportFloater()
{
    if (gIdleCallbacks.containsFunction(CacheReadResponder::saveTexturesWorker, this))
    {
        gIdleCallbacks.deleteFunction(CacheReadResponder::saveTexturesWorker, this);
    }
    releaseMeshLODs(); // <Lumen/>
}

bool ColladaExportFloater::postBuild()
{
    mTitleProgress = getString("texture_progress");
    mTexturePanel = getChild<LLPanel>("textures_panel");
    childSetAction("export_btn", boost::bind(&ColladaExportFloater::onClickExport, this));
    LLSelectMgr::getInstance()->mUpdateSignal.connect(boost::bind(&ColladaExportFloater::updateSelection, this));

    return true;
}

void ColladaExportFloater::draw()
{
    if (mDirty)
    {
        refresh();
        mDirty = false;
    }
    // <Lumen> Creator export: watch the LODs arrive
    if (mLODsPending)
    {
        checkMeshLODs();
    }
    // </Lumen>
    LLFloater::draw();
}

void ColladaExportFloater::dirty()
{
    mDirty = true;
}

void ColladaExportFloater::refresh()
{
    addSelectedObjects();
    onTextureExportCheck();
    addTexturePreview();
    updateUI();
}

void ColladaExportFloater::onOpen(const LLSD& key)
{
    LLObjectSelectionHandle object_selection = LLSelectMgr::getInstance()->getSelection();
    if(!(object_selection->getPrimaryObject()))
    {
        closeFloater();
        return;
    }
    mObjectSelection = LLSelectMgr::getInstance()->getEditSelection();
    refresh();
}

void ColladaExportFloater::updateTitleProgress()
{
    LLSD args;
    args["OBJECT"] = mObjectName;
    args["COUNT"] = llformat("%d", mTexturesToSave.size());
    mTitleProgress.setArgs(args);
    setTitle(mTitleProgress);
}

void ColladaExportFloater::updateUI()
{
    childSetTextArg("NameText", "[NAME]", mObjectName);
    childSetTextArg("exportable_prims", "[COUNT]", llformat("%d", mIncluded));
    childSetTextArg("exportable_prims", "[TOTAL]", llformat("%d", mTotal));
    childSetTextArg("exportable_textures", "[COUNT]", llformat("%d", mNumExportableTextures));
    childSetTextArg("exportable_textures", "[TOTAL]", llformat("%d", mNumTextures));

    LLUIString title = getString("floater_title");
    title.setArg("[OBJECT]", mObjectName);
    setTitle(title);
    childSetEnabled("export_textures_check", mNumExportableTextures);

    // <Lumen> Creator export: the meshes' detail, and which are rigged
    S32 rigged = 0;
    for (const MeshLODs& entry : mMeshLODs)
    {
        rigged += entry.rigged ? 1 : 0;
    }
    LLUIString status = getString(mMeshLODs.empty() ? "lod_none"
                                  : mLODsPending ? "lod_loading"
                                  : mLODsReady < mLODsWanted ? "lod_partial"
                                  : "lod_ready");
    status.setArg("[READY]", llformat("%d", mLODsReady));
    status.setArg("[WANTED]", llformat("%d", mLODsWanted));
    getChild<LLUICtrl>("lod_status")->setValue(status.getString());
    LLUIString rigged_text = getString("rigged_count");
    rigged_text.setArg("[RIGGED]", llformat("%d", rigged));
    rigged_text.setArg("[MESHES]", llformat("%d", (S32)mMeshLODs.size()));
    getChild<LLUICtrl>("rigged_status")->setValue(rigged_text.getString());
    childSetEnabled("export_btn", mIncluded && !mLODsPending);
    // </Lumen>
}

void ColladaExportFloater::onClickExport()
{
    LLFilePickerReplyThread::startPicker(boost::bind(&ColladaExportFloater::onExportFileSelected, this, _1),
        LLFilePicker::FFSAVE_COLLADA, LLDir::getScrubbedFileName(mObjectName + ".dae"));
}

void ColladaExportFloater::onExportFileSelected(const std::vector<std::string>& filenames)
{
    mFilename = filenames[0];

    if (gSavedSettings.getBOOL("DAEExportTextures"))
    {
        saveTextures();
    }
    else
    {
        onTexturesSaved();
    }
}

void ColladaExportFloater::onTextureExportCheck()
{
    bool show_tex_panel = (gSavedSettings.getBOOL("DAEExportTextures") && mNumExportableTextures);

    getChild<LLPanel>("tex_layout_panel")->setVisible(show_tex_panel);
    if (show_tex_panel)
    {
        reshape(EXPANDED_WIDTH, getRect().getHeight());
    }
    else
    {
        reshape(COLLAPSED_WIDTH, getRect().getHeight());
    }
}

void ColladaExportFloater::onTexturesSaved()
{
    // <Lumen> Creator export: the highest LOD in the file chosen, each lower LOD the meshes
    // have of their own beside it as _LOD2, _LOD1, _LOD0.
    //bool success = mSaver.saveDAE(mFilename);
    bool success = saveLOD(3, mFilename);
    std::string details;
    if (success && mSaver.mNumRigged > 0)
    {
        details += llformat(" %d rigged mesh%s saved with weights and a skeleton of %d joints.",
                            mSaver.mNumRigged, mSaver.mNumRigged == 1 ? "" : "es", mSaver.mNumJoints);
    }
    if (success && gSavedSettings.getBOOL("DAEExportLowerLODs"))
    {
        std::string lods;
        for (S32 lod = 2; lod >= 0; --lod)
        {
            const std::string name = lodFilename(mFilename, lod);
            bool has_lod = false;
            for (const MeshLODs& entry : mMeshLODs)
            {
                has_lod = has_lod || lodReady(entry.lod[lod]);
            }
            if (!has_lod)
            {
                continue;
            }
            if (saveLOD(lod, name))
            {
                lods += (lods.empty() ? " Also saved: " : ", ") + gDirUtilp->getBaseFileName(name);
            }
            else
            {
                LL_WARNS("export") << "Could not save LOD " << lod << " to " << name << LL_ENDL;
                details += llformat(" LOD %d could not be saved.", lod);
            }
        }
        details += lods.empty() ? std::string() : lods + ".";
    }
    if (success && mLODsReady < mLODsWanted)
    {
        details += " Some mesh detail had not arrived, so part of it is saved as it was shown.";
    }
    LL_INFOS("export") << "Saved " << mFilename << "." << details << LL_ENDL;
    // </Lumen>
    LLSD args;
    args["OBJECT"] = mObjectName;
    args["FILENAME"] = mFilename;
    args["DETAILS"] = details; // <Lumen/>
    if (success)
    {
        LL_INFOS() << "Collada DAE export successful" << LL_ENDL;
        LLNotificationsUtil::add("ExportColladaSuccess", args);
    }
    else
    {
        LL_WARNS() << "Collada DAE export failed" << LL_ENDL;
        LLNotificationsUtil::add("ExportColladaFailure", args);
    }
    closeFloater();
}

void ColladaExportFloater::addSelectedObjects()
{
    mTotal = 0;
    mIncluded = 0;
    mNumTextures = 0;
    mNumExportableTextures = 0;
    mSaver.mObjects.clear();
    mSaver.mTextures.clear();
    mSaver.mTextureNames.clear();
    if (mObjectSelection)
    {
        LLSelectNode* node = mObjectSelection->getFirstRootNode();
        if (node)
        {
            mCurrentObjectID = node->getObject()->getID();
            mSaver.mOffset = -mObjectSelection->getFirstRootObject()->getRenderPosition();
            mObjectName = node->mName;

            for (LLObjectSelection::iterator iter = mObjectSelection->begin(); iter != mObjectSelection->end(); ++iter)
            {
                mTotal++;
                LLSelectNode* node = *iter;
                if (!node->getObject()->getVolume() || !FSExportPermsCheck::canExportNode(node, true)) continue;
                mIncluded++;
                mSaver.add(node->getObject(), node->mName);
            }

            if (mSaver.mObjects.empty())
            {
                //LLNotificationsUtil::add("ExportFailed");
                releaseMeshLODs(); // <Lumen/> nothing of the last selection's
                return;
            }
        }
        else
        {
            mObjectName = "";
        }
        mSaver.updateTextureInfo();
        mNumTextures = static_cast<S32>(mSaver.mTextures.size());
        mNumExportableTextures = getNumExportableTextures();
    }
    requestMeshLODs(); // <Lumen/>
}

// <Lumen> Creator export

//static
bool ColladaExportFloater::lodReady(const LLVolume* volume)
{
    return volume && volume->isMeshAssetLoaded() && volume->getNumVolumeFaces() > 0;
}

void ColladaExportFloater::releaseMeshLODs()
{
    for (MeshLODs& entry : mMeshLODs)
    {
        for (LLVolume*& volume : entry.lod)
        {
            if (volume)
            {
                LLPrimitive::getVolumeManager()->unrefVolume(volume);
                volume = nullptr;
            }
        }
    }
    mMeshLODs.clear();
    mLODsPending = false;
    mLODsReady = 0;
    mLODsWanted = 0;
}

// Asks for every LOD each mesh in the selection has of its own (only the highest without
// "lower LODs"), and its skin when it is rigged. Nothing new when the meshes are the ones
// already asked for.
void ColladaExportFloater::requestMeshLODs()
{
    std::vector<LLViewerObject*> meshes;
    for (const auto& info : mSaver.mObjects)
    {
        LLViewerObject* obj = info.first;
        if (obj && obj->getPCode() == LL_PCODE_VOLUME && obj->isMesh() && obj->getVolume())
        {
            meshes.push_back(obj);
        }
    }
    bool same = meshes.size() == mMeshLODs.size();
    for (size_t i = 0; same && i < meshes.size(); ++i)
    {
        same = mMeshLODs[i].object.get() == meshes[i];
    }
    if (same)
    {
        return;
    }

    releaseMeshLODs();
    const bool lower = gSavedSettings.getBOOL("DAEExportLowerLODs");
    for (LLViewerObject* obj : meshes)
    {
        LLVOVolume* vobj = static_cast<LLVOVolume*>(obj);
        const LLVolumeParams params = vobj->getVolume()->getParams();
        MeshLODs entry;
        entry.object = obj;
        entry.mesh_id = params.getSculptID();
        entry.rigged = gMeshRepo.hasSkinInfo(entry.mesh_id);
        for (S32 lod = lower ? 0 : 3; lod <= 3; ++lod)
        {
            // A LOD the mesh has none of its own is drawn with the nearest one it has.
            if (lod < 3 && gMeshRepo.getActualMeshLOD(params, lod) != lod)
            {
                continue;
            }
            LLVolume* volume = LLPrimitive::getVolumeManager()->refVolume(params, lod);
            entry.lod[lod] = volume;
            if (volume && !lodReady(volume))
            {
                gMeshRepo.loadMesh(vobj, params, lod);
            }
        }
        if (entry.rigged)
        {
            gMeshRepo.getSkinInfo(entry.mesh_id, vobj);
        }
        mMeshLODs.push_back(entry);
    }
    mLODTimer.start();
    mLODTimer.setTimerExpirySec(LOD_TIMEOUT);
    mLODsPending = !mMeshLODs.empty();
    checkMeshLODs();
}

void ColladaExportFloater::checkMeshLODs()
{
    S32 ready = 0;
    S32 wanted = 0;
    for (const MeshLODs& entry : mMeshLODs)
    {
        for (const LLVolume* volume : entry.lod)
        {
            if (volume)
            {
                ++wanted;
                ready += lodReady(volume) ? 1 : 0;
            }
        }
        if (entry.rigged)
        {
            ++wanted;
            ready += gMeshRepo.getSkinInfo(entry.mesh_id) ? 1 : 0;
        }
    }
    const bool pending = ready < wanted && !mLODTimer.hasExpired();
    if (pending != mLODsPending || ready != mLODsReady || wanted != mLODsWanted)
    {
        if (!pending && ready < wanted)
        {
            LL_WARNS("export") << "Mesh detail: " << ready << " of " << wanted << " arrived within "
                               << LOD_TIMEOUT << " s" << LL_ENDL;
        }
        mLODsPending = pending;
        mLODsReady = ready;
        mLODsWanted = wanted;
        updateUI();
    }
}

// Saves the selection at one LOD: a mesh from that LOD's volume, everything else (and a mesh
// whose LOD 3 did not arrive) as it is drawn. Below LOD 3, only meshes with that LOD of their
// own. False when there was nothing to save or the file could not be written.
bool ColladaExportFloater::saveLOD(S32 lod, const std::string& filename)
{
    const DAESaver::obj_info_t all = mSaver.mObjects;
    DAESaver::obj_info_t objects;
    mSaver.mVolumes.clear();
    for (const auto& info : all)
    {
        LLVolume* volume = nullptr;
        for (const MeshLODs& entry : mMeshLODs)
        {
            if (entry.object.get() == info.first)
            {
                volume = lodReady(entry.lod[lod]) ? entry.lod[lod] : nullptr;
                break;
            }
        }
        if (volume)
        {
            mSaver.mVolumes[info.first] = volume;
        }
        if (volume || lod == 3)
        {
            objects.push_back(info);
        }
    }
    bool saved = false;
    if (!objects.empty())
    {
        mSaver.mObjects = objects;
        saved = mSaver.saveDAE(filename);
        mSaver.mObjects = all;
    }
    mSaver.mVolumes.clear();
    return saved;
}
// </Lumen>

void ColladaExportFloater::updateSelection()
{
    LLObjectSelectionHandle object_selection = LLSelectMgr::getInstance()->getSelection();
    LLSelectNode* node = object_selection->getFirstRootNode();

    if (node && !node->mValid && node->getObject()->getID() == mCurrentObjectID)
    {
        return;
    }

    mObjectSelection = object_selection;
    dirty();
    refresh();
}

S32 ColladaExportFloater::getNumExportableTextures() const
{
    S32 res = 0;
    for (DAESaver::string_list_t::const_iterator t = mSaver.mTextureNames.begin(); t != mSaver.mTextureNames.end(); ++t)
    {
        std::string name = *t;
        if (!name.empty())
        {
            ++res;
        }
    }

    return res;
}


void ColladaExportFloater::addTexturePreview()
{
    S32 num_text = mNumExportableTextures;
    if (num_text == 0) return;
    S32 img_width = 100;
    S32 img_height = img_width + 15;
    S32 panel_height = (num_text / 2 + 1) * (img_height) + 10;
    // *TODO: It would be better to check against a list of controls
    mTexturePanel->deleteAllChildren();
    mTexturePanel->reshape(230, panel_height);
    S32 img_nr = 0;
    for (S32 i=0; i < mSaver.mTextures.size(); i++)
    {
        if (mSaver.mTextureNames[i].empty()) continue;
        S32 left = 8 + (img_nr % 2) * (img_width + 13);
        S32 bottom = panel_height - (10 + (img_nr / 2 + 1) * (img_height));
        LLRect r(left, bottom + img_height, left + img_width, bottom);
        LLTextureCtrl::Params p;
        p.rect(r);
        p.layout("topleft");
        p.name(mSaver.mTextureNames[i]);
        p.image_id(mSaver.mTextures[i]);
        p.tool_tip(mSaver.mTextureNames[i]);
        LLTextureCtrl* texture_block = LLUICtrlFactory::create<LLTextureCtrl>(p);
        mTexturePanel->addChild(texture_block);
        img_nr++;
    }
}

void ColladaExportFloater::saveTextures()
{
    mTexturesToSave.clear();
    for (S32 i=0; i < mSaver.mTextures.size(); i++)
    {
        if (mSaver.mTextureNames[i].empty()) continue;

        mTexturesToSave[mSaver.mTextures[i]] = mSaver.mTextureNames[i];
    }

    mSaver.mImageFormat = DAEExportUtil::image_format_ext[gSavedSettings.getS32("DAEExportTexturesFormat")];

    LL_DEBUGS("export") << "Starting to save textures" << LL_ENDL;
    mTimer.start();
    mTimer.setTimerExpirySec(TEXTURE_DOWNLOAD_TIMEOUT);
    updateTitleProgress();
    gIdleCallbacks.addFunction(CacheReadResponder::saveTexturesWorker, this);
}


ColladaExportFloater::CacheReadResponder::CacheReadResponder(const LLUUID& id, LLImageFormatted* image, std::string name, S32 img_type)
    : mFormattedImage(image), mID(id), mName(name), mImageType(img_type)
{
    setImage(image);
}

void ColladaExportFloater::CacheReadResponder::setData(U8* data, S32 datasize, S32 imagesize, S32 imageformat, bool imagelocal)
{
    if (imageformat == IMG_CODEC_TGA && mFormattedImage->getCodec() == IMG_CODEC_J2C)
    {
        LL_WARNS("export") << "FAILED: texture " << mID << " is formatted as TGA. Not saving." << LL_ENDL;
        mFormattedImage = NULL;
        mImageSize = 0;
        return;
    }

    if (mFormattedImage.notNull())
    {
        if (mFormattedImage->getCodec() == imageformat)
        {
            mFormattedImage->appendData(data, datasize);
        }
        else
        {
            LL_WARNS("export") << "FAILED: texture " << mID << " in wrong format." << LL_ENDL;
            mFormattedImage = NULL;
            mImageSize = 0;
            return;
        }
    }
    else
    {
        mFormattedImage = LLImageFormatted::createFromType(imageformat);
        mFormattedImage->setData(data, datasize);
    }
    mImageSize = imagesize;
    mImageLocal = imagelocal;
}

//virtual
void ColladaExportFloater::CacheReadResponder::completed(bool success)
{
    if (success && mFormattedImage.notNull() && mImageSize > 0)
    {
        bool ok = false;

        // If we are saving jpeg2000, no need to do anything, just write to disk
        if (mImageType == DAEExportUtil::ft_j2c)
        {
            mName += "." + mFormattedImage->getExtension();
            ok = mFormattedImage->save(mName);
        }
        else
        {
            // For other formats we need to decode first
            if (mFormattedImage->updateData() && ( (mFormattedImage->getWidth() * mFormattedImage->getHeight() * mFormattedImage->getComponents()) != 0 ) )
            {
                mFormattedImage->setDiscardLevel(0); // <FS/> [FIRE-35292] Fix for textures getting downscaled and compressed

                LLPointer<LLImageRaw> raw = new LLImageRaw;
                raw->resize(mFormattedImage->getWidth(), mFormattedImage->getHeight(),  mFormattedImage->getComponents());

                if (mFormattedImage->decode(raw, 0))
                {
                    LLPointer<LLImageFormatted> img = NULL;
                    switch (mImageType)
                    {
                    case DAEExportUtil::ft_tga:
                        img = new LLImageTGA;
                        break;
                    case DAEExportUtil::ft_png:
                        img = new LLImagePNG;
                        break;
                    }

                    if (!img.isNull())
                    {
                        if (img->encode(raw, 0))
                        {
                            mName += "." + img->getExtension();
                            ok = img->save(mName);
                        }
                    }
                }
            }
        }

        if (ok)
        {
            LL_DEBUGS("export") << "Saved texture to " << mName << LL_ENDL;
        }
        else
        {
            LL_WARNS("export") << "FAILED to save texture " << mID << LL_ENDL;
        }
    }
    else
    {
        LL_WARNS("export") << "FAILED to save texture " << mID << LL_ENDL;
    }
}

//static
void ColladaExportFloater::CacheReadResponder::saveTexturesWorker(void* data)
{
    ColladaExportFloater* me = (ColladaExportFloater *)data;
    if (me->mTexturesToSave.size() == 0)
    {
        LL_DEBUGS("export") << "Done saving textures" << LL_ENDL;
        me->updateTitleProgress();
        gIdleCallbacks.deleteFunction(saveTexturesWorker, me);
        me->mTimer.stop();
        me->onTexturesSaved();
        return;
    }

    LLUUID id = me->mTexturesToSave.begin()->first;
    LLViewerTexture* imagep = LLViewerTextureManager::findFetchedTexture(id, TEX_LIST_STANDARD);
    if (!imagep)
    {
        me->mTexturesToSave.erase(id);
        me->updateTitleProgress();
        me->mTimer.reset();
        me->mTimer.setTimerExpirySec(TEXTURE_DOWNLOAD_TIMEOUT);
    }
    else
    {
        if (imagep->getDiscardLevel() == 0) // image download is complete
        {
            LL_DEBUGS("export") << "Saving texture " << id << LL_ENDL;
            LLImageFormatted* img = new LLImageJ2C;
            S32 img_type = gSavedSettings.getS32("DAEExportTexturesFormat");
            std::string name = gDirUtilp->getDirName(me->mFilename);
            name += gDirUtilp->getDirDelimiter() + me->mTexturesToSave[id];
            CacheReadResponder* responder = new CacheReadResponder(id, img, name, img_type);
            // <FS:minerjr> [FIRE-35292] Fix for textures getting downscaled and compressed
            //LLAppViewer::getTextureCache()->readFromCache(id, 0, 999999, responder);
            // The above line hard coded the size of data to read from the cached version of the texture as 999999,
            // where now we will calcuate the correct value based upon the texture's full width, height and # of components (3=RGB, 4=RGBA) and
            // the discard level (0)). There is a choice to change the rate, but we seem to use the value of 1/8 compression level
            S32 texture_size = LLImageJ2C::calcDataSizeJ2C(imagep->getFullWidth(), imagep->getFullHeight(), imagep->getComponents(), 0);// , F32 rate) rate = const F32 DEFAULT_COMPRESSION_RATE = 1.f/8.f;
            // Use calculated texture_size (from LLTextureFetch::createRequest see "else if (w*h*c > 0)" statement for more info)
            LLAppViewer::getTextureCache()->readFromCache(id, 0, texture_size, responder);
            // </FS:minerjr> [FIRE-35292]
            me->mTexturesToSave.erase(id);
            me->updateTitleProgress();
            me->mTimer.reset();
            me->mTimer.setTimerExpirySec(TEXTURE_DOWNLOAD_TIMEOUT);
        }
        else if (me->mTimer.hasExpired())
        {
            LL_WARNS("export") << "Timed out downloading texture " << id << LL_ENDL;
            me->mTexturesToSave.erase(id);
            me->updateTitleProgress();
            me->mTimer.reset();
            me->mTimer.setTimerExpirySec(TEXTURE_DOWNLOAD_TIMEOUT);
        }
    }
}

void DAESaver::add(const LLViewerObject* prim, const std::string name)
{
    mObjects.push_back(std::pair<LLViewerObject*,std::string>((LLViewerObject*)prim, name));
}

// <Lumen> Creator export

LLVolume* DAESaver::volumeOf(const LLViewerObject* obj) const
{
    volume_map_t::const_iterator it = mVolumes.find(obj);
    return it != mVolumes.end() ? it->second : obj->getVolume();
}

// The skin of a rigged mesh, when it has arrived and is whole.
const LLMeshSkinInfo* DAESaver::skinOf(const LLViewerObject* obj) const
{
    if (!obj || obj->getPCode() != LL_PCODE_VOLUME || !obj->isMesh())
    {
        return nullptr;
    }
    const LLMeshSkinInfo* skin = static_cast<const LLVOVolume*>(obj)->getSkinInfo();
    if (!skin || skin->mJointNames.empty() || skin->mInvBindMatrix.size() < skin->mJointNames.size())
    {
        return nullptr;
    }
    return skin;
}

// Every joint the skins name, and the joints between them and the root, as nodes. A joint a
// skin names stands where its inverse bind matrix puts it (the first skin naming it decides),
// so the skeleton's rest pose is the pose the mesh was bound in; a joint in between stands at
// its default place under its parent. Joints no skin needs are left out.
void DAESaver::addSkeleton(daeElement* scene, const std::vector<const LLMeshSkinInfo*>& skins)
{
    mSkeletonRoots.clear();
    mNumJoints = 0;
    if (skins.empty())
    {
        return;
    }

    std::map<std::string, glm::mat4> bound;      // world matrix of each joint a skin names
    std::map<std::string, std::string> parent_of; // "" for a root
    std::vector<std::string> order;              // first seen first
    for (const LLMeshSkinInfo* skin : skins)
    {
        for (size_t j = 0; j < skin->mJointNames.size(); ++j)
        {
            const std::string name = canonicalJoint(skin->mJointNames[j]);
            if (bound.find(name) != bound.end())
            {
                continue;
            }
            bound[name] = glm::inverse(toGlm(skin->mInvBindMatrix[j]));

            // How a joint position the mesh carries (uploaded with joint positions) compares:
            // for the log only.
            if (j < skin->mAlternateBindMatrix.size())
            {
                LL_INFOS("export") << "Joint " << name << " has a position override "
                                   << LLVector3(skin->mAlternateBindMatrix[j].getTranslation()) << LL_ENDL;
            }

            // It and every joint above it that is not in yet
            LLJoint* joint = isAgentAvatarValid() ? gAgentAvatarp->getJoint(name) : nullptr;
            std::string current = name;
            while (parent_of.find(current) == parent_of.end())
            {
                LLJoint* parent = joint ? joint->getParent() : nullptr;
                const bool top = !parent || parent->getName() == "mRoot" || parent->getName() == "mScreen";
                parent_of[current] = top ? std::string() : parent->getName();
                order.push_back(current);
                if (top)
                {
                    break;
                }
                joint = parent;
                current = parent->getName();
            }
        }
    }

    // World matrices: bound joints from their skin, the rest from their parent and default place.
    std::map<std::string, glm::mat4> world;
    std::function<glm::mat4(const std::string&)> worldOf = [&](const std::string& name) -> glm::mat4
    {
        auto it = world.find(name);
        if (it != world.end())
        {
            return it->second;
        }
        glm::mat4 m(1.f);
        auto b = bound.find(name);
        if (b != bound.end())
        {
            m = b->second;
        }
        else
        {
            const std::string& parent = parent_of[name];
            LLJoint* joint = isAgentAvatarValid() ? gAgentAvatarp->getJoint(name) : nullptr;
            const LLVector3 pos = joint ? joint->getDefaultPosition() : LLVector3::zero;
            glm::mat4 local(1.f);
            local[3] = glm::vec4(pos.mV[VX], pos.mV[VY], pos.mV[VZ], 1.f);
            m = (parent.empty() ? glm::mat4(1.f) : worldOf(parent)) * local;
        }
        world[name] = m;
        return m;
    };

    std::map<std::string, std::vector<std::string>> children;
    for (const std::string& name : order)
    {
        const std::string& parent = parent_of[name];
        if (parent.empty())
        {
            mSkeletonRoots.push_back(name);
        }
        else
        {
            children[parent].push_back(name);
        }
    }

    std::function<void(daeElement*, const std::string&, const glm::mat4&)> writeJoint =
        [&](daeElement* parent_element, const std::string& name, const glm::mat4& parent_world)
    {
        const glm::mat4 joint_world = worldOf(name);
        daeElement* node = parent_element->add("node");
        node->setAttribute("id", name.c_str());
        node->setAttribute("name", name.c_str());
        node->setAttribute("sid", name.c_str());
        node->setAttribute("type", "JOINT");
        domMatrix* matrix = daeSafeCast<domMatrix>(node->add("matrix"));
        matrix->setAttribute("sid", "transform");
        appendMatrix(matrix->getValue(), glm::inverse(parent_world) * joint_world);
        ++mNumJoints;
        for (const std::string& child : children[name])
        {
            writeJoint(node, child, joint_world);
        }
    };
    for (const std::string& root_joint : mSkeletonRoots)
    {
        writeJoint(scene, root_joint, glm::mat4(1.f));
    }
    LL_INFOS("export") << "Skeleton: " << mNumJoints << " joints, " << bound.size() << " of them weighted" << LL_ENDL;
}
// </Lumen>

void DAESaver::updateTextureInfo()
{
    mTextures.clear();
    mTextureNames.clear();

    for (obj_info_t::iterator obj_iter = mObjects.begin(); obj_iter != mObjects.end(); ++obj_iter)
    {
        LLViewerObject* obj = obj_iter->first;
        S32 num_faces = faceCount(volumeOf(obj), obj); // <Lumen/>
        for (S32 face_num = 0; face_num < num_faces; ++face_num)
        {
            LLTextureEntry* te = obj->getTE(face_num);
            const LLUUID id = te->getID();

            if (std::find(mTextures.begin(), mTextures.end(), id) != mTextures.end()) continue;

            mTextures.push_back(id);
            bool exportable = false;
            LLViewerFetchedTexture* imagep = LLViewerTextureManager::getFetchedTexture(id);
            std::string name;
            std::string description;
            if (LLGridManager::getInstance()->isInSecondLife())
            {
                if (imagep->mComment.find("a") != imagep->mComment.end())
                {
                    if (LLUUID(imagep->mComment["a"]) == gAgentID)
                    {
                        exportable = true;
                        LL_DEBUGS("export") << id <<  " passed texture export comment check." << LL_ENDL;
                    }
                }
            }
            if (exportable)
                FSExportPermsCheck::canExportAsset(id, &name, &description);
            else
                exportable = FSExportPermsCheck::canExportAsset(id, &name, &description);

            if (id != DAEExportUtil::LL_TEXTURE_BLANK && exportable)
            {
                std::string safe_name = gDirUtilp->getScrubbedFileName(name);
                std::replace(safe_name.begin(), safe_name.end(), ' ', '_');
                mTextureNames.push_back(safe_name);
            }
            else
            {
                mTextureNames.push_back(std::string());
            }
        }
    }
}

class v4adapt
{
private:
    LLStrider<LLVector4a> mV4aStrider;
public:
    v4adapt(LLVector4a* vp){ mV4aStrider = vp; }
    inline LLVector3 operator[] (const unsigned int i)
    {
        return LLVector3((F32*)&mV4aStrider[i]);
    }
};

void DAESaver::addSource(daeElement* mesh, const char* src_id, std::string params, const std::vector<F32> &vals)
{
    daeElement* source = mesh->add("source");
    source->setAttribute("id", src_id);
    daeElement* src_array = source->add("float_array");

    src_array->setAttribute("id", llformat("%s-%s", src_id, "array").c_str());
    src_array->setAttribute("count", llformat("%d", vals.size()).c_str());

    for (S32 i = 0; i < vals.size(); i++)
    {
        ((domFloat_array*)src_array)->getValue().append(vals[i]);
    }

    domAccessor* acc = daeSafeCast<domAccessor>(source->add("technique_common accessor"));
    acc->setSource(llformat("#%s-%s", src_id, "array").c_str());
    acc->setCount(vals.size() / params.size());
    acc->setStride(params.size());

    for (std::string::iterator p_iter = params.begin(); p_iter != params.end(); ++p_iter)
    {
        domElement* pX = acc->add("param");
        pX->setAttribute("name", llformat("%c", *p_iter).c_str());
        pX->setAttribute("type", "float");
    }
}

void DAESaver::addPolygons(daeElement* mesh, const char* geomID, const char* materialID, LLViewerObject* obj, int_list_t* faces_to_include)
{
    domPolylist* polylist = daeSafeCast<domPolylist>(mesh->add("polylist"));
    polylist->setMaterial(materialID);

    // Vertices semantic
    {
        domInputLocalOffset* input = daeSafeCast<domInputLocalOffset>(polylist->add("input"));
        input->setSemantic("VERTEX");
        input->setOffset(0);
        input->setSource(llformat("#%s-%s", geomID, "vertices").c_str());
    }

    // Normals semantic
    {
        domInputLocalOffset* input = daeSafeCast<domInputLocalOffset>(polylist->add("input"));
        input->setSemantic("NORMAL");
        input->setOffset(0);
        input->setSource(llformat("#%s-%s", geomID, "normals").c_str());
    }

    // UV semantic
    {
        domInputLocalOffset* input = daeSafeCast<domInputLocalOffset>(polylist->add("input"));
        input->setSemantic("TEXCOORD");
        input->setOffset(0);
        if(gSavedSettings.getBOOL("DAEExportSingleUVMap"))
        {
            input->setSource(llformat("#%s-%s", "unified", "map0").c_str());
        }
        else
        {
            input->setSource(llformat("#%s-%s", geomID, "map0").c_str());
        }
    }

    // Save indices
    domP* p = daeSafeCast<domP>(polylist->add("p"));
    domPolylist::domVcount *vcount = daeSafeCast<domPolylist::domVcount>(polylist->add("vcount"));
    S32 index_offset = 0;
    S32 num_tris = 0;
    for (S32 face_num = 0, num_faces = faceCount(volumeOf(obj), obj); face_num < num_faces; face_num++) // <Lumen/>
    {
        if (skipFace(obj->getTE(face_num))) continue;

        const LLVolumeFace* face = (LLVolumeFace*)&volumeOf(obj)->getVolumeFace(face_num); // <Lumen/>

        if (faces_to_include == NULL || (std::find(faces_to_include->begin(), faces_to_include->end(), face_num) != faces_to_include->end()))
        {
            for (S32 i = 0; i < face->mNumIndices; i++)
            {
                // FIRE-24016 Allow >64k verts in exported mesh
                // Contributed by Angus Boyd
                U32 index = index_offset + face->mIndices[i];
                (p->getValue()).append(index);
                if (i % 3 == 0)
                {
                    (vcount->getValue()).append(3);
                    num_tris++;
                }
            }
        }
        index_offset += face->mNumVertices;
    }
    polylist->setCount(num_tris);
}

void DAESaver::transformTexCoord(S32 num_vert, LLVector2* coord, LLVector3* positions, LLVector3* normals, LLTextureEntry* te, LLVector3 scale)
{
    F32 cosineAngle = cos(te->getRotation());
    F32 sinAngle = sin(te->getRotation());

    for (S32 ii=0; ii<num_vert; ii++)
    {
        if (LLTextureEntry::TEX_GEN_PLANAR == te->getTexGen())
        {
            LLVector3 normal = normals[ii];
            LLVector3 pos = positions[ii];
            LLVector3 binormal;
            F32 d = normal * LLVector3::x_axis;
            if (d >= 0.5f || d <= -0.5f)
            {
                binormal = LLVector3::y_axis;
                if (normal.mV[0] < 0)
                    binormal *= -1.0f;
            }
            else
            {
                binormal = LLVector3::x_axis;
                if (normal.mV[1] > 0)
                    binormal *= -1.0f;
            }
            LLVector3 tangent = binormal % normal;
            LLVector3 scaledPos = pos.scaledVec(scale);
            coord[ii].mV[0] = 1.f + ((binormal * scaledPos) * 2.f - 0.5f);
            coord[ii].mV[1] = -((tangent * scaledPos) * 2.f - 0.5f);
        }

        F32 repeatU;
        F32 repeatV;
        te->getScale(&repeatU, &repeatV);
        F32 tX = coord[ii].mV[0] - 0.5f;
        F32 tY = coord[ii].mV[1] - 0.5f;

        F32 offsetU;
        F32 offsetV;
        te->getOffset(&offsetU, &offsetV);

        coord[ii].mV[0] = (tX * cosineAngle + tY * sinAngle) * repeatU + offsetU + 0.5f;
        coord[ii].mV[1] = (-tX * sinAngle + tY * cosineAngle) * repeatV + offsetV + 0.5f;
    }
}

bool DAESaver::saveDAE(std::string filename)
{
    // Collada expects file and folder names to be escaped
    // Note: cdom::nativePathToUri()
    // Same as in LLDAELoader::OpenFile()
    const char* allowed =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        "abcdefghijklmnopqrstuvwxyz"
        "0123456789"
        "%-._~:\"|\\/";
    std::string uri_filename = LLURI::escape(filename, allowed);

    mAllMaterials.clear();
    mTotalNumMaterials = 0;
    DAE dae;
    // First set the filename to save
    daeElement* root = dae.add(uri_filename);

    // Obligatory elements in header
    daeElement* asset = root->add("asset");
    // Get ISO format time
    time_t rawtime;
    time(&rawtime);
    struct tm* utc_time = gmtime(&rawtime);
    std::string date = llformat("%04d-%02d-%02dT%02d:%02d:%02d", utc_time->tm_year + 1900, utc_time->tm_mon + 1, utc_time->tm_mday, utc_time->tm_hour, utc_time->tm_min, utc_time->tm_sec);
    daeElement* created = asset->add("created");
    created->setCharData(date);
    daeElement* modified = asset->add("modified");
    modified->setCharData(date);
    daeElement* unit = asset->add("unit");
    unit->setAttribute("name", "meter");
    unit->setAttribute("value", "1");
    daeElement* up_axis = asset->add("up_axis");
    up_axis->setCharData("Z_UP");

    // File creator
    std::string author = "Unknown";
    if (!gAgentUsername.empty())
        author = gAgentUsername;

    daeElement* contributor = asset->add("contributor");
    contributor->add("author")->setCharData(author);
    contributor->add("authoring_tool")->setCharData(LLVersionInfo::getInstance()->getChannelAndVersion());

    daeElement* images = root->add("library_images");
    daeElement* geomLib = root->add("library_geometries");
    daeElement* effects = root->add("library_effects");
    daeElement* materials = root->add("library_materials");
    // <Lumen> Creator export: rigged meshes get their weights in a skin controller, and one
    // skeleton in the scene holds every joint they use. The controllers come before the
    // scene: Blender's importer reads the file in order, and a scene naming a controller it
    // has not met yet leaves the mesh unbound ("Cannot find skin by controller data UID").
    mNumRigged = 0;
    mNumJoints = 0;
    std::vector<const LLMeshSkinInfo*> skins;
    for (const auto& info : mObjects)
    {
        if (const LLMeshSkinInfo* skin = skinOf(info.first))
        {
            skins.push_back(skin);
        }
    }
    daeElement* controllers = skins.empty() ? nullptr : root->add("library_controllers");
    // </Lumen>
    daeElement* scene = root->add("library_visual_scenes visual_scene");
    scene->setAttribute("id", "Scene");
    scene->setAttribute("name", "Scene");

    if (gSavedSettings.getBOOL("DAEExportTextures"))
    {
        generateImagesSection(images);
    }

    S32 prim_nr = 0;

    addSkeleton(scene, skins); // <Lumen/>

    for (obj_info_t::iterator obj_iter = mObjects.begin(); obj_iter != mObjects.end(); ++obj_iter)
    {
        LLViewerObject* obj = obj_iter->first;

        std::string name = "";
        if (name.empty()) name = llformat("prim%d", prim_nr++);

        const char* geomID = name.c_str();
        // <Lumen> The object's own name on its node and geometry, for whoever opens the file
        const std::string displayName = colladaName(obj_iter->second, name);
        // </Lumen>

        daeElement* geom = geomLib->add("geometry");
        geom->setAttribute("id", llformat("%s-%s", geomID, "mesh").c_str());
        geom->setAttribute("name", displayName.c_str()); // <Lumen/>
        daeElement* mesh = geom->add("mesh");

        std::vector<F32> position_data;
        std::vector<F32> normal_data;
        std::vector<F32> uv_data;
        bool applyTexCoord = gSavedSettings.getBOOL("DAEExportTextureParams");
        bool consolidateUVMap = gSavedSettings.getBOOL("DAEExportSingleUVMap");

        // <Lumen> Rigged: the positions and normals in the skeleton's space (the bind shape
        // matrix, which also undoes the upload's normalising, baked in, as the viewer skins),
        // and per vertex its joints and weights.
        const LLMeshSkinInfo* skin = skinOf(obj);
        glm::mat4 bind_shape(1.f);
        glm::mat3 normal_matrix(1.f);
        const S32 joint_count = skin ? (S32)skin->mJointNames.size() : 0;
        std::vector<S32> weight_counts;               // per vertex: how many joints
        std::vector<std::pair<S32, F32>> influences;  // per vertex, in order: joint, weight
        if (skin)
        {
            bind_shape = toGlm(skin->mBindShapeMatrix);
            normal_matrix = glm::transpose(glm::inverse(glm::mat3(bind_shape)));
        }
        // </Lumen>

        S32 num_faces = faceCount(volumeOf(obj), obj); // <Lumen/>
        for (S32 face_num = 0; face_num < num_faces; face_num++)
        {
            if (skipFace(obj->getTE(face_num))) continue;

            const LLVolumeFace* face = (LLVolumeFace*)&volumeOf(obj)->getVolumeFace(face_num); // <Lumen/>

            v4adapt verts(face->mPositions);
            v4adapt norms(face->mNormals);

            LLVector2* newCoord = NULL;

            if (applyTexCoord)
            {
                newCoord = new LLVector2[face->mNumVertices];
                LLVector3* newPos = new LLVector3[face->mNumVertices];
                LLVector3* newNormal = new LLVector3[face->mNumVertices];
                for (S32 i = 0; i < face->mNumVertices; i++)
                {
                    newPos[i] = verts[i];
                    newNormal[i] = norms[i];
                    newCoord[i] = face->mTexCoords[i];
                }
                transformTexCoord(face->mNumVertices, newCoord, newPos, newNormal, obj->getTE(face_num), obj->getScale());
                delete[] newPos;
                delete[] newNormal;
            }

            for (S32 i=0; i < face->mNumVertices; i++)
            {
                // <Lumen>
                //const LLVector3 v = verts[i];
                LLVector3 v = verts[i];
                LLVector3 n = norms[i];
                if (skin)
                {
                    const glm::vec4 p = bind_shape * glm::vec4(v.mV[VX], v.mV[VY], v.mV[VZ], 1.f);
                    v.set(p.x, p.y, p.z);
                    glm::vec3 nn = normal_matrix * glm::vec3(n.mV[VX], n.mV[VY], n.mV[VZ]);
                    const F32 len = glm::length(nn);
                    nn = len > 0.f ? nn / len : nn;
                    n.set(nn.x, nn.y, nn.z);

                    // As LLVolume packs them: the joint in the integer part, the weight in the
                    // fraction; an empty slot is 0. No weight at all means the first joint.
                    S32 count = 0;
                    F32 sum = 0.f;
                    std::pair<S32, F32> slot[4];
                    if (face->mWeights && joint_count > 0)
                    {
                        const F32* w = face->mWeights[i].getF32ptr();
                        for (S32 k = 0; k < 4; ++k)
                        {
                            const F32 value = llmax(w[k], 0.f);
                            const S32 joint = (S32)floorf(value);
                            const F32 weight = value - (F32)joint;
                            if (weight > 0.f && joint < joint_count)
                            {
                                slot[count++] = { joint, weight };
                                sum += weight;
                            }
                        }
                    }
                    if (count == 0)
                    {
                        slot[count++] = { 0, 1.f };
                        sum = 1.f;
                    }
                    weight_counts.push_back(count);
                    for (S32 k = 0; k < count; ++k)
                    {
                        influences.emplace_back(slot[k].first, slot[k].second / sum);
                    }
                }
                // </Lumen>
                position_data.push_back(v.mV[VX]);
                position_data.push_back(v.mV[VY]);
                position_data.push_back(v.mV[VZ]);

                //const LLVector3 n = norms[i]; // <Lumen/>
                normal_data.push_back(n.mV[VX]);
                normal_data.push_back(n.mV[VY]);
                normal_data.push_back(n.mV[VZ]);

                const LLVector2 uv = applyTexCoord ? newCoord[i] : face->mTexCoords[i];

                uv_data.push_back(uv.mV[VX]);
                uv_data.push_back(uv.mV[VY]);
            }

            if (applyTexCoord)
            {
                delete[] newCoord;
            }
        }

        addSource(mesh, llformat("%s-%s", geomID, "positions").c_str(), "XYZ", position_data);
        addSource(mesh, llformat("%s-%s", geomID, "normals").c_str(), "XYZ", normal_data);
        if(consolidateUVMap)
        {
            addSource(mesh, llformat("%s-%s", "unified", "map0").c_str(), "ST", uv_data);
        }
        else
        {
            addSource(mesh, llformat("%s-%s", geomID, "map0").c_str(), "ST", uv_data);
        }


        // Add the <vertices> element
        {
            daeElement* verticesNode = mesh->add("vertices");
            verticesNode->setAttribute("id", llformat("%s-%s", geomID, "vertices").c_str());
            daeElement* verticesInput = verticesNode->add("input");
            verticesInput->setAttribute("semantic", "POSITION");
            verticesInput->setAttribute("source", llformat("#%s-%s", geomID, "positions").c_str());
        }

        material_list_t objMaterials;
        getMaterials(obj, &objMaterials);

        // Add triangles
        if (gSavedSettings.getBOOL("DAEExportConsolidateMaterials"))
        {
            for (S32 objMaterial = 0; objMaterial < objMaterials.size(); objMaterial++)
            {
                int_list_t faces;
                getFacesWithMaterial(obj, objMaterials[objMaterial], &faces);
                std::string matName = objMaterials[objMaterial].name;
                addPolygons(mesh, geomID, (matName + "-material").c_str(), obj, &faces);
            }
        }
        else
        {
            S32 mat_nr = 0;
            for (S32 face_num = 0; face_num < num_faces; face_num++)
            {
                if (skipFace(obj->getTE(face_num))) continue;
                int_list_t faces;
                faces.push_back(face_num);
                std::string matName = objMaterials[mat_nr++].name;
                addPolygons(mesh, geomID, (matName + "-material").c_str(), obj, &faces);
            }
        }

        daeElement* node = scene->add("node");
        node->setAttribute("type", "NODE");
        node->setAttribute("id", geomID);
        //node->setAttribute("name", geomID);
        node->setAttribute("name", displayName.c_str()); // <Lumen/>

        // Set tranform matrix (node position, rotation and scale)
        domMatrix* matrix = (domMatrix*)node->add("matrix");
        // <Lumen> A rigged mesh is already where the skeleton puts it.
        if (skin)
        {
            appendMatrix(matrix->getValue(), glm::mat4(1.f));
        }
        else
        {
        // </Lumen>
        LLXform srt;
        srt.setScale(obj->getScale());
        srt.setPosition(obj->getRenderPosition() + mOffset);
        srt.setRotation(obj->getRenderRotation());
        LLMatrix4 m4;
        srt.getLocalMat4(m4);
        for (int i=0; i<4; i++)
            for (int j=0; j<4; j++)
                (matrix->getValue()).append(m4.mMatrix[j][i]);
        } // <Lumen/>

        // Geometry of the node
        // <Lumen> A rigged mesh through its skin controller, bound to the skeleton
        //daeElement* nodeGeometry = node->add("instance_geometry");
        daeElement* nodeGeometry = nullptr;
        if (skin && controllers)
        {
            const std::string ctrlID = name + "-skin";
            const std::string jointsID = ctrlID + "-joints";
            const std::string posesID = ctrlID + "-bind_poses";
            const std::string weightsID = ctrlID + "-weights";

            daeElement* controller = controllers->add("controller");
            controller->setAttribute("id", ctrlID.c_str());
            controller->setAttribute("name", (displayName + "-skin").c_str());
            domSkin* skinElement = daeSafeCast<domSkin>(controller->add("skin"));
            skinElement->setAttribute("source", llformat("#%s-mesh", geomID).c_str());
            // The bind shape matrix is in the positions already.
            daeElement* bind_shape_matrix = skinElement->add("bind_shape_matrix");
            appendMatrix(daeSafeCast<domSkin::domBind_shape_matrix>(bind_shape_matrix)->getValue(), glm::mat4(1.f));

            // Joints, by the skeleton's names
            {
                daeElement* source = skinElement->add("source");
                source->setAttribute("id", jointsID.c_str());
                domName_array* names = daeSafeCast<domName_array>(source->add("Name_array"));
                names->setAttribute("id", (jointsID + "-array").c_str());
                names->setAttribute("count", llformat("%d", joint_count).c_str());
                for (S32 j = 0; j < joint_count; ++j)
                {
                    // The array holds bare char pointers: the name goes through the DOM's
                    // string table, which keeps it, never a temporary's buffer.
                    const daeStringRef joint_name(canonicalJoint(skin->mJointNames[j]).c_str());
                    names->getValue().append((daeString)joint_name);
                }
                domAccessor* acc = daeSafeCast<domAccessor>(source->add("technique_common accessor"));
                acc->setSource(("#" + jointsID + "-array").c_str());
                acc->setCount(joint_count);
                acc->setStride(1);
                daeElement* param = acc->add("param");
                param->setAttribute("name", "JOINT");
                param->setAttribute("type", "name");
            }
            // Inverse bind matrices, as uploaded
            {
                std::vector<F32> poses;
                for (S32 j = 0; j < joint_count; ++j)
                {
                    const glm::mat4 m = toGlm(skin->mInvBindMatrix[j]);
                    for (int row = 0; row < 4; ++row)
                    {
                        for (int col = 0; col < 4; ++col)
                        {
                            poses.push_back(m[col][row]);
                        }
                    }
                }
                daeElement* source = skinElement->add("source");
                source->setAttribute("id", posesID.c_str());
                daeElement* array = source->add("float_array");
                array->setAttribute("id", (posesID + "-array").c_str());
                array->setAttribute("count", llformat("%d", (S32)poses.size()).c_str());
                for (F32 f : poses)
                {
                    ((domFloat_array*)array)->getValue().append(f);
                }
                domAccessor* acc = daeSafeCast<domAccessor>(source->add("technique_common accessor"));
                acc->setSource(("#" + posesID + "-array").c_str());
                acc->setCount(joint_count);
                acc->setStride(16);
                daeElement* param = acc->add("param");
                param->setAttribute("name", "TRANSFORM");
                param->setAttribute("type", "float4x4");
            }
            // Weights, one per influence
            {
                daeElement* source = skinElement->add("source");
                source->setAttribute("id", weightsID.c_str());
                daeElement* array = source->add("float_array");
                array->setAttribute("id", (weightsID + "-array").c_str());
                array->setAttribute("count", llformat("%d", (S32)influences.size()).c_str());
                for (const auto& influence : influences)
                {
                    ((domFloat_array*)array)->getValue().append(influence.second);
                }
                domAccessor* acc = daeSafeCast<domAccessor>(source->add("technique_common accessor"));
                acc->setSource(("#" + weightsID + "-array").c_str());
                acc->setCount(influences.size());
                acc->setStride(1);
                daeElement* param = acc->add("param");
                param->setAttribute("name", "WEIGHT");
                param->setAttribute("type", "float");
            }
            {
                daeElement* joints = skinElement->add("joints");
                daeElement* input = joints->add("input");
                input->setAttribute("semantic", "JOINT");
                input->setAttribute("source", ("#" + jointsID).c_str());
                input = joints->add("input");
                input->setAttribute("semantic", "INV_BIND_MATRIX");
                input->setAttribute("source", ("#" + posesID).c_str());
            }
            {
                domSkin::domVertex_weights* vertex_weights = daeSafeCast<domSkin::domVertex_weights>(skinElement->add("vertex_weights"));
                vertex_weights->setAttribute("count", llformat("%d", (S32)weight_counts.size()).c_str());
                daeElement* input = vertex_weights->add("input");
                input->setAttribute("semantic", "JOINT");
                input->setAttribute("source", ("#" + jointsID).c_str());
                input->setAttribute("offset", "0");
                input = vertex_weights->add("input");
                input->setAttribute("semantic", "WEIGHT");
                input->setAttribute("source", ("#" + weightsID).c_str());
                input->setAttribute("offset", "1");
                domSkin::domVertex_weights::domVcount* vcount = daeSafeCast<domSkin::domVertex_weights::domVcount>(vertex_weights->add("vcount"));
                for (S32 count : weight_counts)
                {
                    vcount->getValue().append(count);
                }
                domSkin::domVertex_weights::domV* v = daeSafeCast<domSkin::domVertex_weights::domV>(vertex_weights->add("v"));
                for (size_t k = 0; k < influences.size(); ++k)
                {
                    v->getValue().append(influences[k].first);
                    v->getValue().append((domInt)k);
                }
            }

            nodeGeometry = node->add("instance_controller");
            nodeGeometry->setAttribute("url", ("#" + ctrlID).c_str());
            for (const std::string& root_joint : mSkeletonRoots)
            {
                nodeGeometry->add("skeleton")->setCharData("#" + root_joint);
            }
            ++mNumRigged;
        }
        else
        {
            nodeGeometry = node->add("instance_geometry");
        }
        // </Lumen>

        // Bind materials
        daeElement* tq = nodeGeometry->add("bind_material technique_common");
        for (S32 objMaterial = 0; objMaterial < objMaterials.size(); objMaterial++)
        {
            std::string matName = objMaterials[objMaterial].name;
            daeElement* instanceMaterial = tq->add("instance_material");
            instanceMaterial->setAttribute("symbol", (matName + "-material").c_str());
            instanceMaterial->setAttribute("target", ("#" + matName + "-material").c_str());
        }

        if (!skin || !controllers) // <Lumen/> a controller's url is set above
        nodeGeometry->setAttribute("url", llformat("#%s-%s", geomID, "mesh").c_str());

    }

    // Effects (face texture, color, alpha)
    generateEffects(effects);

    // Materials
    for (S32 objMaterial = 0; objMaterial < mAllMaterials.size(); objMaterial++)
    {
        daeElement* mat = materials->add("material");
        mat->setAttribute("id", (mAllMaterials[objMaterial].name + "-material").c_str());
        daeElement* matEffect = mat->add("instance_effect");
        matEffect->setAttribute("url", ("#" + mAllMaterials[objMaterial].name + "-fx").c_str());
    }

    root->add("scene instance_visual_scene")->setAttribute("url", "#Scene");

    return dae.writeAll();
}

bool DAESaver::skipFace(LLTextureEntry *te)
{
    return (gSavedSettings.getBOOL("DAEExportSkipTransparent")
        && (te->getColor().mV[3] < 0.01f || te->getID() == DAEExportUtil::LL_TEXTURE_TRANSPARENT));
}

DAESaver::MaterialInfo DAESaver::getMaterial(LLTextureEntry* te)
{
    if (gSavedSettings.getBOOL("DAEExportConsolidateMaterials"))
    {
        for (S32 i=0; i < mAllMaterials.size(); i++)
        {
            if (mAllMaterials[i].matches(te))
            {
                return mAllMaterials[i];
            }
        }
    }

    MaterialInfo ret;
    ret.textureID = te->getID();
    ret.color = te->getColor();
    ret.name = llformat("Material%d", mAllMaterials.size());
    mAllMaterials.push_back(ret);
    return mAllMaterials[mAllMaterials.size() - 1];
}

void DAESaver::getMaterials(LLViewerObject* obj, material_list_t* ret)
{
    S32 num_faces = faceCount(volumeOf(obj), obj); // <Lumen/>
    for (S32 face_num = 0; face_num < num_faces; ++face_num)
    {
        LLTextureEntry* te = obj->getTE(face_num);

        if (skipFace(te)) continue;

        MaterialInfo mat = getMaterial(te);
        if (!gSavedSettings.getBOOL("DAEExportConsolidateMaterials")
            || std::find(ret->begin(), ret->end(), mat) == ret->end())
        {
            ret->push_back(mat);
        }
    }
}

void DAESaver::getFacesWithMaterial(LLViewerObject* obj, MaterialInfo& mat, int_list_t* ret)
{
    S32 num_faces = faceCount(volumeOf(obj), obj); // <Lumen/>
    for (S32 face_num = 0; face_num < num_faces; ++face_num)
    {
        if (mat == getMaterial(obj->getTE(face_num)))
        {
            ret->push_back(face_num);
        }
    }
}

void DAESaver::generateEffects(daeElement *effects)
{
    // Effects (face color, alpha)
    bool export_textures = gSavedSettings.getBOOL("DAEExportTextures");

    for (S32 mat = 0; mat < mAllMaterials.size(); mat++)
    {
        LLColor4 color = mAllMaterials[mat].color;
        domEffect* effect = (domEffect*)effects->add("effect");
        effect->setId((mAllMaterials[mat].name + "-fx").c_str());
        daeElement* profile = effect->add("profile_COMMON");
        std::string colladaName;

        if (export_textures)
        {
            LLUUID textID;
            S32 i = 0;
            for (; i < mTextures.size(); i++)
            {
                if (mAllMaterials[mat].textureID == mTextures[i])
                {
                    textID = mTextures[i];
                    break;
                }
            }

            if (!textID.isNull() && !mTextureNames[i].empty())
            {
                colladaName = mTextureNames[i] + "_" + mImageFormat;
                daeElement* newparam = profile->add("newparam");
                newparam->setAttribute("sid", (colladaName + "-surface").c_str());
                daeElement* surface = newparam->add("surface");
                surface->setAttribute("type", "2D");
                surface->add("init_from")->setCharData(colladaName.c_str());
                newparam = profile->add("newparam");
                newparam->setAttribute("sid", (colladaName + "-sampler").c_str());
                newparam->add("sampler2D source")->setCharData((colladaName + "-surface").c_str());
            }
        }

        daeElement* t = profile->add("technique");
        t->setAttribute("sid", "common");
        domElement* phong = t->add("phong");
        domElement* diffuse = phong->add("diffuse");
        // Only one <color> or <texture> can appear inside diffuse element
        if (!colladaName.empty())
        {
            daeElement* txtr = diffuse->add("texture");
            txtr->setAttribute("texture", (colladaName + "-sampler").c_str());
            txtr->setAttribute("texcoord", colladaName.c_str());
        }
        else
        {
            daeElement* diffuseColor = diffuse->add("color");
            diffuseColor->setAttribute("sid", "diffuse");
            diffuseColor->setCharData(llformat("%f %f %f %f", color.mV[0], color.mV[1], color.mV[2], color.mV[3]).c_str());
            phong->add("transparency float")->setCharData(llformat("%f", color.mV[3]).c_str());
        }
    }
}

void DAESaver::generateImagesSection(daeElement* images)
{
    for (S32 i=0; i < mTextureNames.size(); i++)
    {
        std::string name = mTextureNames[i];
        if (name.empty()) continue;
        std::string colladaName = name + "_" + mImageFormat;
        daeElement* image = images->add("image");
        image->setAttribute("id", colladaName.c_str());
        image->setAttribute("name", colladaName.c_str());
        image->add("init_from")->setCharData(LLURI::escape(name + "." + mImageFormat));
    }
}
