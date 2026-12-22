#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class EditorAssetSource;

// Pure C++20 Doom 3 image decoders & image program evaluator (no idLib or engine dependencies).
// Shared identically between dhewm3 and quakerayeditor via d3_qray_adapter.

bool DecodeD3DdsToRgba8(const uint8_t *data, size_t size, int &outWidth, int &outHeight,
                        std::vector<uint8_t> &outRgba, bool *outIsRxgbNormal = nullptr);

bool DecodeD3TgaToRgba8(const uint8_t *data, size_t size, int &outWidth, int &outHeight,
                        std::vector<uint8_t> &outRgba);

bool DecodeD3ImageBytesToRgba8(const uint8_t *data, size_t size, int &outWidth, int &outHeight,
                                std::vector<uint8_t> &outRgba, bool *outIsRxgbNormal = nullptr);

void ResampleD3Rgba8(const std::vector<uint8_t> &src, int srcW, int srcH, int dstW, int dstH,
                     std::vector<uint8_t> &outRgba);

bool D3RgbaHasTransparentAlpha(const std::vector<uint8_t> &rgba);
void ApplyD3LumaAlpha(std::vector<uint8_t> &rgba);

std::string BuildD3CompressedImageProgramDdsPath(const std::string &imageExpr);

bool CanResolveD3ImageFromAssets(const EditorAssetSource *assets, const std::string &imageExpr);

bool ExtractD3HeightmapPath(const std::string &bumpExpr, std::string &outHeightPath);

bool LoadD3ImageFromAssets(const EditorAssetSource *assets, const std::string &imageExpr,
                           std::vector<uint8_t> &outRgba, uint32_t &outWidth, uint32_t &outHeight,
                           std::string &outResolvedPath, bool *outIsRxgbNormal = nullptr);

// Parallel level-load predecode: reads raw file bytes on the calling thread (EditorAssetSource::ReadFile
// is not thread-safe) and decodes all requested expressions concurrently, caching results for
// subsequent LoadD3ImageFromAssets calls. Clear after level load finishes to release memory.
void PredecodeD3ImagesForLevelLoad(const EditorAssetSource *assets,
                                   const std::vector<std::string> &imageExprs);
void ClearD3PredecodedImageCache();
size_t GetD3PredecodedImageCount();
