/**
 * @file daeexport.h
 * @brief A system which allows saving in-world objects to Collada .DAE files for offline texturizing/shading.
 * @authors Latif Khalifa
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

#ifndef DAEEXPORT_H_
#define DAEEXPORT_H_

#include "llfloater.h"
#include "lltextureentry.h"
#include "lltexturecache.h"
#include "llvolume.h"

class LLViewerObject;
class LLObjectSelection;
class LLMeshSkinInfo;
class  daeElement;

class DAESaver
{
public:
    class MaterialInfo
    {
    public:
        LLUUID textureID;
        LLColor4 color;
        std::string name;

        bool matches(LLTextureEntry* te) const
        {
            return (textureID == te->getID()) && (color == te->getColor());
        }

        bool operator== (const MaterialInfo& rhs)
        {
            return (textureID == rhs.textureID) && (color == rhs.color) && (name == rhs.name);
        }

        bool operator!= (const MaterialInfo& rhs)
        {
            return !(*this == rhs);
        }

        MaterialInfo() = default;

        MaterialInfo(const MaterialInfo& rhs)
        {
            textureID = rhs.textureID;
            color = rhs.color;
            name = rhs.name;
        }

        MaterialInfo& operator= (const MaterialInfo& rhs)
        {
            textureID = rhs.textureID;
            color = rhs.color;
            name = rhs.name;
            return *this;
        }

    };

    typedef std::vector<std::pair<LLViewerObject*,std::string> > obj_info_t;
    typedef std::vector<LLUUID> id_list_t;
    typedef std::vector<std::string> string_list_t;
    typedef std::vector<S32> int_list_t;
    typedef std::vector<MaterialInfo> material_list_t;

    material_list_t mAllMaterials;
    id_list_t mTextures;
    string_list_t mTextureNames;
    obj_info_t mObjects;
    LLVector3 mOffset;
    std::string mImageFormat;
    S32 mTotalNumMaterials;

    DAESaver() {};
    void updateTextureInfo();
    void add(const LLViewerObject* prim, const std::string name);
    bool saveDAE(std::string filename);

    // <Lumen> Creator export. The volume saveDAE reads for an object: a mesh's LOD, which the
    // floater loads and puts here before each save; an object not in the map is read from its
    // own volume, the detail it is drawn at.
    typedef std::map<const LLViewerObject*, LLVolume*> volume_map_t;
    volume_map_t mVolumes;
    // Set by saveDAE: objects written as rigged mesh (with weights and skeleton), and joints in
    // the skeleton.
    S32 mNumRigged = 0;
    S32 mNumJoints = 0;
    // </Lumen>

private:
    // <Lumen>
    std::vector<std::string> mSkeletonRoots; // ids of the skeleton's root joints (normally mPelvis)
    LLVolume* volumeOf(const LLViewerObject* obj) const;
    const LLMeshSkinInfo* skinOf(const LLViewerObject* obj) const;
    void addSkeleton(daeElement* scene, const std::vector<const LLMeshSkinInfo*>& skins);
    // </Lumen>
    void transformTexCoord(S32 num_vert, LLVector2* coord, LLVector3* positions, LLVector3* normals, LLTextureEntry* te, LLVector3 scale);
    void addSource(daeElement* mesh, const char* src_id, std::string params, const std::vector<F32> &vals);
    void addPolygons(daeElement* mesh, const char* geomID, const char* materialID, LLViewerObject* obj, int_list_t* faces_to_include);
    bool skipFace(LLTextureEntry *te);
    MaterialInfo getMaterial(LLTextureEntry* te);
    void getMaterials(LLViewerObject* obj, material_list_t* ret);
    void getFacesWithMaterial(LLViewerObject* obj, MaterialInfo& mat, int_list_t* ret);
    void generateEffects(daeElement *effects);
    void generateImagesSection(daeElement* images);
};

class ColladaExportFloater : public LLFloater
{
public:
    ColladaExportFloater(const LLSD& key);
    bool postBuild() override;
    void updateSelection();

protected:
    void onTexturesSaved();

    LLSafeHandle<LLObjectSelection> mObjectSelection;
    LLTimer mTimer;
    typedef std::map<LLUUID, std::string> texture_list_t;
    texture_list_t mTexturesToSave;
    std::string mFilename;

private:
    virtual ~ColladaExportFloater();
    void draw() override;
    void onOpen(const LLSD& key) override;
    void refresh() override;
    void dirty();
    void onClickExport();
    void onExportFileSelected(const std::vector<std::string>& filenames);
    void onTextureExportCheck();
    void saveTextures();
    void addSelectedObjects();
    void addTexturePreview();
    void updateTitleProgress();
    void updateUI();
    S32 getNumExportableTextures() const;

    // <Lumen> Creator export: every mesh's LODs, asked for when the selection is read and
    // held (referenced) until it changes or the floater closes. lod[n] is null when the mesh
    // has no LOD n of its own.
    struct MeshLODs
    {
        LLPointer<LLViewerObject> object;
        LLUUID mesh_id;
        bool rigged = false;
        LLVolume* lod[4] = { nullptr, nullptr, nullptr, nullptr };
    };
    std::vector<MeshLODs> mMeshLODs;
    LLTimer mLODTimer;
    bool mLODsPending = false;
    S32 mLODsReady = 0;
    S32 mLODsWanted = 0;
    void requestMeshLODs();
    void releaseMeshLODs();
    void checkMeshLODs();
    static bool lodReady(const LLVolume* volume);
    bool saveLOD(S32 lod, const std::string& filename);
    // </Lumen>

    DAESaver mSaver;
    S32 mTotal;
    S32 mIncluded;
    S32 mNumTextures;
    S32 mNumExportableTextures;
    std::string mObjectName;
    LLUIString mTitleProgress;
    LLPanel* mTexturePanel;
    LLUUID mCurrentObjectID;
    bool mDirty;

    class CacheReadResponder : public LLTextureCache::ReadResponder
    {
        friend class ColladaExportFloater;
    private:
        LLPointer<LLImageFormatted> mFormattedImage;
        LLUUID mID;
        std::string mName;
        S32 mImageType;

    public:
        CacheReadResponder(const LLUUID& id, LLImageFormatted* image, std::string name, S32 img_type);

        void setData(U8* data, S32 datasize, S32 imagesize, S32 imageformat, bool imagelocal) override;
        void completed(bool success) override;
        static void saveTexturesWorker(void* data);
    };
};

#endif // DAEEXPORT_H_
