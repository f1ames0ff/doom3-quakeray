#pragma once

#include "Scene.h"

#include <cstdint>
#include <string>
#include <vector>

class EditorAssetSource;
struct qr_rig_s;
typedef struct qr_rig_s qr_rig_t;

// Pure C++20 Doom 3 LWO2/LWOB, ASE, and ASCII .md5mesh model loader + rig bridge.
// Shared identically between dhewm3 and quakerayeditor via d3_qray_adapter.

struct D3Md5Joint
{
    std::string name;
    int parent = -1;
    float pos[3] = { 0.0f, 0.0f, 0.0f };
    float quat[4] = { 0.0f, 0.0f, 0.0f, 1.0f }; // { -qx, -qy, -qz, +qw } for QR_Rig_Mat34FromPosQuat
    float bindMat12[12] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
    };
};

struct D3Md5Weight
{
    uint32_t joint = 0;
    float bias = 0.0f;
    float pos[3] = { 0.0f, 0.0f, 0.0f };
};

struct D3Md5Vert
{
    float uv[2] = { 0.0f, 0.0f };
    uint32_t firstWeight = 0;
    uint32_t numWeights = 0;
    float bindPos[3] = { 0.0f, 0.0f, 0.0f };
};

struct D3Md5Mesh
{
    std::string shader;
    std::vector<D3Md5Vert> verts;
    std::vector<uint32_t> indices; // Reversed CCW (i0, i2, i1)
    std::vector<D3Md5Weight> weights;
};

struct D3ParsedMd5Rig
{
    std::string path;
    std::vector<D3Md5Joint> joints;
    std::vector<D3Md5Mesh> meshes;
};

struct D3ParsedModelSection
{
    std::string surfaceName;
    std::string materialName;
    std::vector<QrVertex> vertices; // CCW local Doom 3 units, zero-based packed normals/UVs
    std::vector<uint32_t> indices;
};

struct D3ParsedModel
{
    std::string path;
    std::vector<D3ParsedModelSection> sections;
    float boundsMin[3] = { 0.0f, 0.0f, 0.0f };
    float boundsMax[3] = { 0.0f, 0.0f, 0.0f };
    bool hasBounds = false;
};

bool LoadD3LwoMemory(const uint8_t *data, size_t size, const std::string &path,
                     D3ParsedModel &outModel, std::string &outError);

bool LoadD3AseMemory(const char *data, size_t size, const std::string &path,
                     D3ParsedModel &outModel, std::string &outError);

bool LoadD3Md5MeshMemory(const char *data, size_t size, const std::string &path,
                         D3ParsedModel &outModel, D3ParsedMd5Rig *outRig,
                         std::string &outError);

qr_rig_t *BuildD3Md5QrRig(const D3ParsedMd5Rig &md5);

// Builds a 2-pose MD5 rig (bind + current pose). When the pose does not match the joint count
// the second pose falls back to the bind pose. Used by the runtime ragdoll bridge.
qr_rig_t *BuildD3Md5QrRigPosed(const D3ParsedMd5Rig &md5, const float *poseMats12, uint32_t poseNumJoints);

bool LoadD3Md5RigFromAssets(const EditorAssetSource *assets, const std::string &modelPath,
                            D3ParsedMd5Rig &outRig, std::string &outError);

bool LoadD3ModelMemory(const std::vector<uint8_t> &bytes, const std::string &path,
                       D3ParsedModel &outModel, std::string &outError);

bool LoadD3ModelFromAssets(const EditorAssetSource *assets, const std::string &modelPath,
                           D3ParsedModel &outModel, std::string &outError);

bool CanLoadD3PreviewModel(const std::string &modelPath, const EditorAssetSource &assets);
bool LoadD3PreviewModel(const std::string &modelPath, const EditorAssetSource &assets,
                        EditorPreviewModel &outModel, std::string &outError);

struct D3Md5AnimJoint
{
    std::string name;
    int parent = -1;
    uint32_t flags = 0u;
    uint32_t startIndex = 0u;
    float basePos[3] = { 0.0f, 0.0f, 0.0f };
    float baseQuat[3] = { 0.0f, 0.0f, 0.0f };
};

struct D3Md5Anim
{
    std::string path;
    float frameRate = 24.0f;
    uint32_t numAnimatedComponents = 0u;
    std::vector<D3Md5AnimJoint> hierarchy;
    std::vector<std::vector<float>> frames;
};

bool LoadD3Md5AnimMemory(const char *data, size_t size, const std::string &path,
                         D3Md5Anim &outAnim, std::string &outError);

bool LoadD3Md5AnimFromAssets(const EditorAssetSource *assets, const std::string &animPath,
                             D3Md5Anim &outAnim, std::string &outError);
