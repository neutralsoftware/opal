//
// command_buffer.cpp
// As part of the Atlas project
// Created by Max Van den Eynde in 2025
// --------------------------------------------------
// Description: The Command Buffer implementation for drawing commands
// Copyright (c) 2025 maxvdec
//

#include "diagnostics.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <glad/glad.h>
#include <memory>
#include <opal/opal.h>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#ifdef METAL
#include "metal_state.h"
#ifdef __APPLE__
#include <objc/message.h>
#include <objc/runtime.h>
#endif
#endif

#ifdef VULKAN
#include "vulkan_state.h"
#include <SDL3/SDL_video.h>
#include <vulkan/vulkan_core.h>
#endif

namespace opal {

CommandBuffer::~CommandBuffer() {
#ifdef METAL
    metal::releaseCommandBufferState(this);
#elif VULKAN
    vulkan::releaseCommandBufferState(this);
#endif
}

#ifdef METAL
namespace {

constexpr NS::UInteger kVertexStreamBufferIndex = 24;
constexpr NS::UInteger kInstanceStreamBufferIndex = 25;
constexpr float kIdentityInstanceMatrix[16] = {
    1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};

template <typename T> inline T alignUp(T value, T alignment) {
    if (alignment <= 1) {
        return value;
    }
    return (value + alignment - 1) / alignment * alignment;
}

std::vector<std::shared_ptr<Texture>>
collectColorAttachments(const std::shared_ptr<Framebuffer> &framebuffer) {
    std::vector<std::shared_ptr<Texture>> colors;
    if (framebuffer == nullptr) {
        return colors;
    }
    const int drawLimit = framebuffer->getDrawBufferCount();
    int colorIndex = 0;
    for (const auto &attachment : framebuffer->attachments) {
        if (attachment.type == Attachment::Type::Color &&
            attachment.texture != nullptr) {
            if (drawLimit >= 0 && colorIndex >= drawLimit) {
                break;
            }
            colors.push_back(attachment.texture);
            colorIndex++;
        }
    }
    return colors;
}

std::shared_ptr<Texture>
collectDepthAttachment(const std::shared_ptr<Framebuffer> &framebuffer) {
    if (framebuffer == nullptr) {
        return nullptr;
    }
    for (const auto &attachment : framebuffer->attachments) {
        if (attachment.texture == nullptr) {
            continue;
        }
        if (attachment.type == Attachment::Type::Depth ||
            attachment.type == Attachment::Type::DepthStencil) {
            return attachment.texture;
        }
    }
    return nullptr;
}

std::shared_ptr<Texture>
collectStencilAttachment(const std::shared_ptr<Framebuffer> &framebuffer) {
    if (framebuffer == nullptr) {
        return nullptr;
    }
    for (const auto &attachment : framebuffer->attachments) {
        if (attachment.texture == nullptr) {
            continue;
        }
        if (attachment.type == Attachment::Type::Stencil ||
            attachment.type == Attachment::Type::DepthStencil) {
            return attachment.texture;
        }
    }
    return nullptr;
}

void ensureDefaultAuxiliaryTextures(Device *device, int width, int height) {
    if (device == nullptr || width <= 0 || height <= 0) {
        return;
    }

    auto &deviceState = metal::deviceState(device);
    if (deviceState.brightTexture == nullptr ||
        deviceState.brightTexture->width != width ||
        deviceState.brightTexture->height != height) {
        deviceState.brightTexture =
            Texture::create(TextureType::Texture2D, TextureFormat::Rgba16F,
                            width, height, TextureDataFormat::Rgba, nullptr, 1);
    }

    if (deviceState.depthTexture == nullptr ||
        deviceState.depthTexture->width != width ||
        deviceState.depthTexture->height != height) {
        deviceState.depthTexture = Texture::create(
            TextureType::Texture2D, TextureFormat::Depth32F, width, height,
            TextureDataFormat::DepthComponent, nullptr, 1);
    }
}

void updateLayerDrawableSize(Device *device, int width, int height) {
    if (device == nullptr || width <= 0 || height <= 0) {
        return;
    }
    auto &deviceState = metal::deviceState(device);
    if (deviceState.context == nullptr) {
        return;
    }
    auto &contextState = metal::contextState(deviceState.context);
    if (contextState.layer == nullptr) {
        return;
    }
    contextState.layer->setDrawableSize(
        CGSizeMake(static_cast<double>(width), static_cast<double>(height)));
}

#ifdef __APPLE__
using CocoaObj = void *;

inline CocoaObj sendObjCId(CocoaObj object, const char *selector) {
    return reinterpret_cast<CocoaObj (*)(CocoaObj, SEL)>(objc_msgSend)(
        object, sel_registerName(selector));
}

inline double sendObjCDouble(CocoaObj object, const char *selector) {
    return reinterpret_cast<double (*)(CocoaObj, SEL)>(objc_msgSend)(
        object, sel_registerName(selector));
}

struct CocoaPoint {
    double x;
    double y;
};

struct CocoaSize {
    double width;
    double height;
};

struct CocoaRect {
    CocoaPoint origin;
    CocoaSize size;
};

inline CocoaRect sendObjCRect(CocoaObj object, const char *selector) {
    return reinterpret_cast<CocoaRect (*)(CocoaObj, SEL)>(objc_msgSend)(
        object, sel_registerName(selector));
}

void queryMetalDrawableSizeFromView(void *view, int fallbackWidth,
                                    int fallbackHeight, int *width,
                                    int *height) {
    int resultWidth = std::max(1, fallbackWidth);
    int resultHeight = std::max(1, fallbackHeight);
    if (view != nullptr) {
        CocoaObj targetView = view;
        CocoaRect bounds = sendObjCRect(targetView, "bounds");
        double scale = 1.0;
        CocoaObj hostWindow = sendObjCId(targetView, "window");
        if (hostWindow != nullptr) {
            const double backingScale =
                sendObjCDouble(hostWindow, "backingScaleFactor");
            if (backingScale > 0.0) {
                scale = backingScale;
            }
        }

        resultWidth =
            std::max(1, static_cast<int>(std::lround(
                            std::max(1.0, bounds.size.width) * scale)));
        resultHeight =
            std::max(1, static_cast<int>(std::lround(
                            std::max(1.0, bounds.size.height) * scale)));
    }

    if (width != nullptr) {
        *width = resultWidth;
    }
    if (height != nullptr) {
        *height = resultHeight;
    }
}

void updateMetalLayerFrameFromView(Device *device, void *view) {
    if (device == nullptr || view == nullptr) {
        return;
    }
    auto &deviceState = metal::deviceState(device);
    if (deviceState.context == nullptr) {
        return;
    }
    auto &contextState = metal::contextState(deviceState.context);
    if (contextState.layer == nullptr) {
        return;
    }

    CocoaObj targetView = view;
    CocoaRect bounds = sendObjCRect(targetView, "bounds");
    reinterpret_cast<void (*)(CocoaObj, SEL, CocoaRect)>(objc_msgSend)(
        reinterpret_cast<CocoaObj>(contextState.layer),
        sel_registerName("setFrame:"), bounds);

    double scale = 1.0;
    CocoaObj hostWindow = sendObjCId(targetView, "window");
    if (hostWindow != nullptr) {
        const double backingScale =
            sendObjCDouble(hostWindow, "backingScaleFactor");
        if (backingScale > 0.0) {
            scale = backingScale;
        }
    }
    reinterpret_cast<void (*)(CocoaObj, SEL, double)>(objc_msgSend)(
        reinterpret_cast<CocoaObj>(contextState.layer),
        sel_registerName("setContentsScale:"), scale);
}
#endif

void configureColorAttachmentForClear(MTL::RenderPassDescriptor *pass,
                                      uint32_t colorCount,
                                      const float clearColor[4],
                                      bool clearRequested) {
    if (pass == nullptr) {
        return;
    }
    for (uint32_t i = 0; i < colorCount; ++i) {
        auto *attachment = pass->colorAttachments()->object(i);
        if (attachment == nullptr || attachment->texture() == nullptr) {
            continue;
        }
        if (clearRequested) {
            attachment->setLoadAction(MTL::LoadActionClear);
            attachment->setClearColor(MTL::ClearColor::Make(
                clearColor[0], clearColor[1], clearColor[2], clearColor[3]));
        } else {
            attachment->setLoadAction(MTL::LoadActionLoad);
        }
        attachment->setStoreAction(MTL::StoreActionStore);
    }
}

void configureDepthAttachmentForClear(MTL::RenderPassDescriptor *pass,
                                      float clearDepth, bool clearRequested) {
    if (pass == nullptr) {
        return;
    }
    auto *depthAttachment = pass->depthAttachment();
    if (depthAttachment != nullptr && depthAttachment->texture() != nullptr) {
        depthAttachment->setLoadAction(clearRequested ? MTL::LoadActionClear
                                                      : MTL::LoadActionLoad);
        depthAttachment->setStoreAction(MTL::StoreActionStore);
        depthAttachment->setClearDepth(static_cast<double>(clearDepth));
    }
    auto *stencilAttachment = pass->stencilAttachment();
    if (stencilAttachment != nullptr &&
        stencilAttachment->texture() != nullptr) {
        stencilAttachment->setLoadAction(clearRequested ? MTL::LoadActionClear
                                                        : MTL::LoadActionLoad);
        stencilAttachment->setStoreAction(MTL::StoreActionStore);
        stencilAttachment->setClearStencil(0);
    }
}

uint32_t requiredColorOutputs(const std::shared_ptr<Pipeline> &pipeline) {
    if (pipeline == nullptr || pipeline->shaderProgram == nullptr) {
        return 1;
    }
    auto &programState = metal::programState(pipeline->shaderProgram.get());
    return programState.fragmentColorOutputs > 0
               ? programState.fragmentColorOutputs
               : 1;
}

std::shared_ptr<Texture> fallbackTexture2D() {
    if (Device::globalInstance == nullptr) {
        return nullptr;
    }
    static std::shared_ptr<Texture> texture = nullptr;
    if (texture == nullptr) {
        const unsigned char black[4] = {0, 0, 0, 255};
        texture = Texture::create(TextureType::Texture2D, TextureFormat::Rgba8,
                                  1, 1, TextureDataFormat::Rgba, black, 1);
        texture->setFilterMode(TextureFilterMode::Nearest,
                               TextureFilterMode::Nearest);
        texture->setWrapMode(TextureAxis::S, TextureWrapMode::ClampToEdge);
        texture->setWrapMode(TextureAxis::T, TextureWrapMode::ClampToEdge);
    }
    return texture;
}

std::shared_ptr<Texture> fallbackTexture2DArray() {
    if (Device::globalInstance == nullptr) {
        return nullptr;
    }
    static std::shared_ptr<Texture> texture = nullptr;
    if (texture == nullptr) {
        const unsigned char black[4] = {0, 0, 0, 255};
        texture =
            Texture::create(TextureType::Texture2DArray, TextureFormat::Rgba8,
                            1, 1, TextureDataFormat::Rgba, black, 1);
        texture->setFilterMode(TextureFilterMode::Nearest,
                               TextureFilterMode::Nearest);
        texture->setWrapMode(TextureAxis::S, TextureWrapMode::ClampToEdge);
        texture->setWrapMode(TextureAxis::T, TextureWrapMode::ClampToEdge);
    }
    return texture;
}

std::shared_ptr<Texture> fallbackTextureCube() {
    if (Device::globalInstance == nullptr) {
        return nullptr;
    }
    static std::shared_ptr<Texture> texture = nullptr;
    if (texture == nullptr) {
        const unsigned char black[4] = {0, 0, 0, 255};
        texture =
            Texture::create(TextureType::TextureCubeMap, TextureFormat::Rgba8,
                            1, 1, TextureDataFormat::Rgba, nullptr, 1);
        texture->setFilterMode(TextureFilterMode::Nearest,
                               TextureFilterMode::Nearest);
        texture->setWrapMode(TextureAxis::S, TextureWrapMode::ClampToEdge);
        texture->setWrapMode(TextureAxis::T, TextureWrapMode::ClampToEdge);
        texture->setWrapMode(TextureAxis::R, TextureWrapMode::ClampToEdge);
        for (int face = 0; face < 6; ++face) {
            texture->updateFace(face, black, 1, 1, TextureDataFormat::Rgba);
        }
    }
    return texture;
}

std::shared_ptr<Texture> fallbackTexture3D() {
    if (Device::globalInstance == nullptr) {
        return nullptr;
    }
    static std::shared_ptr<Texture> texture = nullptr;
    if (texture == nullptr) {
        const unsigned char black[4] = {0, 0, 0, 255};
        texture = Texture::create3D(TextureFormat::Rgba8, 1, 1, 1,
                                    TextureDataFormat::Rgba, black);
        texture->setParameters3D(
            TextureWrapMode::ClampToEdge, TextureWrapMode::ClampToEdge,
            TextureWrapMode::ClampToEdge, TextureFilterMode::Nearest,
            TextureFilterMode::Nearest);
    }
    return texture;
}

std::shared_ptr<Texture> fallbackTextureForType(TextureType type) {
    switch (type) {
    case TextureType::TextureCubeMap:
        return fallbackTextureCube();
    case TextureType::Texture3D:
        return fallbackTexture3D();
    case TextureType::Texture2DArray:
        return fallbackTexture2DArray();
    case TextureType::Texture2D:
    default:
        return fallbackTexture2D();
    }
}

#ifdef __APPLE__
bool encodeMetalFXSpatialUpscale(
    CommandBuffer *commandBuffer, Device *device,
    const std::shared_ptr<Texture> &sourceTexture) {
    if (commandBuffer == nullptr || device == nullptr ||
        sourceTexture == nullptr) {
        return false;
    }

    auto &state = metal::commandBufferState(commandBuffer);
    auto &deviceState = metal::deviceState(device);
    auto &sourceState = metal::textureState(sourceTexture.get());
    if (deviceState.device == nullptr || deviceState.queue == nullptr ||
        sourceState.texture == nullptr) {
        return false;
    }

    MTL::Texture *destinationTexture = nullptr;
    if (state.passDescriptor != nullptr) {
        auto *colorAttachment =
            state.passDescriptor->colorAttachments()->object(0);
        if (colorAttachment != nullptr) {
            destinationTexture = colorAttachment->texture();
        }
    }
    if (destinationTexture == nullptr && state.drawable != nullptr) {
        destinationTexture = state.drawable->texture();
    }

    if (destinationTexture == nullptr ||
        sourceState.texture == destinationTexture) {
        return false;
    }
    if (sourceState.texture->sampleCount() != 1 ||
        destinationTexture->sampleCount() != 1) {
        return false;
    }

    if (state.encoder != nullptr) {
        state.encoder->endEncoding();
        state.encoder = nullptr;
        state.textureBindingsInitialized = false;
    }
    if (state.computeEncoder != nullptr) {
        state.computeEncoder->endEncoding();
        state.computeEncoder = nullptr;
    }
    if (state.commandBuffer == nullptr) {
        state.commandBuffer = deviceState.queue->commandBuffer();
    }
    if (state.commandBuffer == nullptr) {
        return false;
    }

    Class descriptorClass =
        reinterpret_cast<Class>(objc_getClass("MTLFXSpatialScalerDescriptor"));
    if (descriptorClass == nullptr) {
        return false;
    }

    auto sendIdNoArgs = [](id obj, SEL selector) -> id {
        return ((id (*)(id, SEL))objc_msgSend)(obj, selector);
    };
    auto sendVoidUInteger = [](id obj, SEL selector, NS::UInteger value) {
        ((void (*)(id, SEL, NS::UInteger))objc_msgSend)(obj, selector, value);
    };
    auto sendVoidPixelFormat = [](id obj, SEL selector,
                                  MTL::PixelFormat value) {
        ((void (*)(id, SEL, MTL::PixelFormat))objc_msgSend)(obj, selector,
                                                            value);
    };
    auto sendVoidId = [](id obj, SEL selector, id value) {
        ((void (*)(id, SEL, id))objc_msgSend)(obj, selector, value);
    };

    id descriptor = sendIdNoArgs(reinterpret_cast<id>(descriptorClass),
                                 sel_registerName("alloc"));
    descriptor = sendIdNoArgs(descriptor, sel_registerName("init"));
    if (descriptor == nullptr) {
        return false;
    }

    sendVoidUInteger(descriptor, sel_registerName("setInputWidth:"),
                     sourceState.texture->width());
    sendVoidUInteger(descriptor, sel_registerName("setInputHeight:"),
                     sourceState.texture->height());
    sendVoidUInteger(descriptor, sel_registerName("setOutputWidth:"),
                     destinationTexture->width());
    sendVoidUInteger(descriptor, sel_registerName("setOutputHeight:"),
                     destinationTexture->height());
    sendVoidPixelFormat(descriptor, sel_registerName("setColorTextureFormat:"),
                        sourceState.texture->pixelFormat());
    sendVoidPixelFormat(descriptor, sel_registerName("setOutputTextureFormat:"),
                        destinationTexture->pixelFormat());

    id scaler = ((id (*)(id, SEL, id))objc_msgSend)(
        descriptor, sel_registerName("newSpatialScalerWithDevice:"),
        reinterpret_cast<id>(deviceState.device));
    ((void (*)(id, SEL))objc_msgSend)(descriptor, sel_registerName("release"));

    if (scaler == nullptr) {
        return false;
    }

    sendVoidId(scaler, sel_registerName("setColorTexture:"),
               reinterpret_cast<id>(sourceState.texture));
    sendVoidId(scaler, sel_registerName("setOutputTexture:"),
               reinterpret_cast<id>(destinationTexture));
    sendVoidId(scaler, sel_registerName("encodeToCommandBuffer:"),
               reinterpret_cast<id>(state.commandBuffer));

    ((void (*)(id, SEL))objc_msgSend)(scaler, sel_registerName("release"));
    state.hasDraw = true;
    return true;
}
#endif

MTL::RenderPipelineState *
getRenderPipelineState(Device *device,
                       const std::shared_ptr<Pipeline> &pipeline,
                       const std::array<MTL::PixelFormat, 8> &colorFormats,
                       uint32_t colorCount, MTL::PixelFormat depthFormat,
                       MTL::PixelFormat stencilFormat, uint32_t sampleCount) {
    if (device == nullptr || pipeline == nullptr ||
        pipeline->shaderProgram == nullptr) {
        return nullptr;
    }

    auto &deviceState = metal::deviceState(device);
    auto &pipelineState = metal::pipelineState(pipeline.get());
    auto &programState = metal::programState(pipeline->shaderProgram.get());
    if (deviceState.device == nullptr ||
        programState.vertexFunction == nullptr ||
        programState.fragmentFunction == nullptr) {
        return nullptr;
    }

    std::string key = metal::makePipelineKey(
        colorFormats, colorCount, depthFormat, stencilFormat, sampleCount);
    key +=
        "|" + std::to_string(static_cast<int>(pipelineState.blendingEnabled));
    key += "|" + std::to_string(static_cast<int>(pipelineState.blendSrc));
    key += "|" + std::to_string(static_cast<int>(pipelineState.blendDst));
    key += "|" + std::to_string(static_cast<int>(pipelineState.blendOp));
    key += "|" + std::to_string(static_cast<int>(pipelineState.colorWriteMask));
    key +=
        "|" + std::to_string(static_cast<int>(pipelineState.depthTestEnabled));
    key +=
        "|" + std::to_string(static_cast<int>(pipelineState.depthWriteEnabled));
    key += "|" + std::to_string(static_cast<int>(pipelineState.depthCompare));
    auto cacheIt = pipelineState.renderPipelineCache.find(key);
    if (cacheIt != pipelineState.renderPipelineCache.end()) {
        return cacheIt->second;
    }

    MTL::RenderPipelineDescriptor *descriptor =
        MTL::RenderPipelineDescriptor::alloc()->init();
    descriptor->setVertexFunction(programState.vertexFunction);
    descriptor->setFragmentFunction(programState.fragmentFunction);
    descriptor->setSampleCount(std::max<uint32_t>(1, sampleCount));
    if (pipelineState.vertexDescriptor != nullptr) {
        descriptor->setVertexDescriptor(pipelineState.vertexDescriptor);
    }

    for (uint32_t i = 0; i < colorCount && i < colorFormats.size(); ++i) {
        auto *attachment = descriptor->colorAttachments()->object(i);
        if (attachment == nullptr) {
            continue;
        }
        attachment->setPixelFormat(colorFormats[i]);
        attachment->setWriteMask(pipelineState.colorWriteMask);
        attachment->setBlendingEnabled(pipelineState.blendingEnabled);
        if (pipelineState.blendingEnabled) {
            attachment->setRgbBlendOperation(pipelineState.blendOp);
            attachment->setAlphaBlendOperation(pipelineState.blendOp);
            attachment->setSourceRGBBlendFactor(pipelineState.blendSrc);
            attachment->setDestinationRGBBlendFactor(pipelineState.blendDst);
            attachment->setSourceAlphaBlendFactor(pipelineState.blendSrc);
            attachment->setDestinationAlphaBlendFactor(pipelineState.blendDst);
        }
    }

    if (depthFormat != MTL::PixelFormatInvalid) {
        descriptor->setDepthAttachmentPixelFormat(depthFormat);
    }
    if (stencilFormat != MTL::PixelFormatInvalid) {
        descriptor->setStencilAttachmentPixelFormat(stencilFormat);
    }

    NS::Error *error = nullptr;
    MTL::RenderPipelineState *created =
        deviceState.device->newRenderPipelineState(descriptor, &error);
    descriptor->release();
    if (created == nullptr) {
        std::string message = "Failed to create Metal render pipeline";
        if (error != nullptr && error->localizedDescription() != nullptr) {
            message += ": ";
            message += error->localizedDescription()->utf8String();
        }
        throw std::runtime_error(message);
    }

    pipelineState.renderPipelineCache[key] = created;
    return created;
}

void uploadUniformBuffers(const std::shared_ptr<Pipeline> &pipeline,
                          MTL::RenderCommandEncoder *encoder,
                          MTL::Device *device) {
    if (pipeline == nullptr || encoder == nullptr || device == nullptr ||
        pipeline->shaderProgram == nullptr) {
        return;
    }

    auto &programState = metal::programState(pipeline->shaderProgram.get());
    auto &pipelineState = metal::pipelineState(pipeline.get());

    for (const auto &binding : programState.bindings) {
        auto uploadStage = [&](metal::MetalProgramStage stage) {
            uint32_t key = metal::stageBindingKey(binding.index, stage);
            auto shaderBufferIt = pipelineState.shaderBuffers.find(key);
            if (shaderBufferIt != pipelineState.shaderBuffers.end() &&
                shaderBufferIt->second != nullptr) {
                auto &bufferState =
                    metal::bufferState(shaderBufferIt->second.get());
                if (bufferState.buffer == nullptr) {
                    throw std::runtime_error(
                        "Metal shader buffer is not initialized");
                }
                if (stage == metal::MetalProgramStage::Fragment) {
                    encoder->setFragmentBuffer(bufferState.buffer, 0,
                                               binding.index);
                } else {
                    encoder->setVertexBuffer(bufferState.buffer, 0,
                                             binding.index);
                }
                return;
            }
            auto &bytes = pipelineState.uniformData[key];
            size_t requiredSize = 0;
            auto bindingSizeIt = programState.bindingSize.find(key);
            if (bindingSizeIt != programState.bindingSize.end()) {
                requiredSize = bindingSizeIt->second;
            }
            if (bytes.size() < requiredSize) {
                bytes.resize(requiredSize, 0);
            }
            if (bytes.empty()) {
                return;
            }

            if (bytes.size() <= 4096) {
                if (stage == metal::MetalProgramStage::Fragment) {
                    encoder->setFragmentBytes(bytes.data(), bytes.size(),
                                              binding.index);
                } else {
                    encoder->setVertexBytes(bytes.data(), bytes.size(),
                                            binding.index);
                }
                return;
            }

            MTL::Buffer *inlineBuffer =
                device->newBuffer(bytes.data(),
                                  static_cast<NS::UInteger>(alignUp(
                                      bytes.size(), static_cast<size_t>(16))),
                                  MTL::ResourceStorageModeShared);
            if (inlineBuffer == nullptr) {
                throw std::runtime_error(
                    "Failed to allocate Metal uniform buffer");
            }
            if (stage == metal::MetalProgramStage::Fragment) {
                encoder->setFragmentBuffer(inlineBuffer, 0, binding.index);
            } else {
                encoder->setVertexBuffer(inlineBuffer, 0, binding.index);
            }
            inlineBuffer->release();
        };

        if (binding.vertexStage) {
            uploadStage(metal::MetalProgramStage::Vertex);
        }
        if (binding.fragmentStage) {
            uploadStage(metal::MetalProgramStage::Fragment);
        }
    }
}

void bindTextures(CommandBuffer *commandBuffer,
                  const std::shared_ptr<Pipeline> &pipeline,
                  MTL::RenderCommandEncoder *encoder, MTL::Device *device) {
    if (commandBuffer == nullptr || pipeline == nullptr || encoder == nullptr ||
        device == nullptr) {
        return;
    }

    auto &commandState = metal::commandBufferState(commandBuffer);
    auto &pipelineState = metal::pipelineState(pipeline.get());
    std::array<MTL::Texture *, 32> desiredTextures{};
    std::array<MTL::SamplerState *, 32> desiredSamplers{};
    desiredTextures.fill(nullptr);
    desiredSamplers.fill(nullptr);

    for (const auto &pair : pipelineState.texturesByUnit) {
        int unit = pair.first;
        const auto &texture = pair.second;
        if (unit < 0 || unit >= static_cast<int>(desiredTextures.size()) ||
            texture == nullptr) {
            continue;
        }
        auto &textureState = metal::textureState(texture.get());
        if (textureState.texture == nullptr) {
            continue;
        }
        if (textureState.sampler == nullptr) {
            metal::rebuildTextureSampler(texture.get(), device);
        }
        desiredTextures[static_cast<size_t>(unit)] = textureState.texture;
        desiredSamplers[static_cast<size_t>(unit)] = textureState.sampler;
    }

    const auto *programState = pipeline->shaderProgram
        ? &metal::programState(pipeline->shaderProgram.get()) : nullptr;
    if (programState != nullptr) {
        for (const auto &binding : programState->textureTypesByBinding) {
            int unit = binding.first;
            if (unit < 0 || unit >= static_cast<int>(desiredTextures.size())) {
                continue;
            }
            size_t unitIndex = static_cast<size_t>(unit);
            if (desiredTextures[unitIndex] != nullptr) {
                continue;
            }
            auto fallback = fallbackTextureForType(binding.second);
            if (fallback == nullptr) {
                continue;
            }
            auto &fallbackState = metal::textureState(fallback.get());
            if (fallbackState.texture == nullptr) {
                continue;
            }
            if (fallbackState.sampler == nullptr) {
                metal::rebuildTextureSampler(fallback.get(), device);
            }
            desiredTextures[unitIndex] = fallbackState.texture;
            desiredSamplers[unitIndex] = fallbackState.sampler;
        }
    }

    if (!commandState.textureBindingsInitialized) {
        commandState.boundVertexTextures.fill(nullptr);
        commandState.boundFragmentTextures.fill(nullptr);
        commandState.boundVertexSamplers.fill(nullptr);
        commandState.boundFragmentSamplers.fill(nullptr);
        commandState.textureBindingsInitialized = true;
    }

    constexpr size_t maxRenderSamplerUnits = 16;
    for (size_t unit = 0; unit < desiredTextures.size(); ++unit) {
        MTL::Texture *desiredTexture = desiredTextures[unit];

        if (commandState.boundVertexTextures[unit] != desiredTexture) {
            encoder->setVertexTexture(desiredTexture,
                                      static_cast<NS::UInteger>(unit));
            commandState.boundVertexTextures[unit] = desiredTexture;
        }
        if (commandState.boundFragmentTextures[unit] != desiredTexture) {
            encoder->setFragmentTexture(desiredTexture,
                                        static_cast<NS::UInteger>(unit));
            commandState.boundFragmentTextures[unit] = desiredTexture;
        }
    }

    const auto samplerForUnit = [&](size_t unit, const auto &samplerTextures) {
        const auto texture = samplerTextures.find(static_cast<int>(unit));
        if (texture == samplerTextures.end())
            return desiredSamplers[unit];
        if (texture->second < 0 || static_cast<size_t>(texture->second) >= desiredSamplers.size())
            return static_cast<MTL::SamplerState *>(nullptr);
        return desiredSamplers[static_cast<size_t>(texture->second)];
    };
    for (size_t unit = 0; unit < maxRenderSamplerUnits; ++unit) {
        auto *vertexSampler = programState
            ? samplerForUnit(unit, programState->vertexSamplerTextures) : desiredSamplers[unit];
        auto *fragmentSampler = programState
            ? samplerForUnit(unit, programState->fragmentSamplerTextures) : desiredSamplers[unit];
        if (commandState.boundVertexSamplers[unit] != vertexSampler) {
            encoder->setVertexSamplerState(vertexSampler, static_cast<NS::UInteger>(unit));
            commandState.boundVertexSamplers[unit] = vertexSampler;
        }
        if (commandState.boundFragmentSamplers[unit] != fragmentSampler) {
            encoder->setFragmentSamplerState(fragmentSampler, static_cast<NS::UInteger>(unit));
            commandState.boundFragmentSamplers[unit] = fragmentSampler;
        }
    }
}

MTL::ComputePipelineState *
getComputePipelineState(Device *device,
                        const std::shared_ptr<Pipeline> &pipeline) {
    if (device == nullptr || pipeline == nullptr ||
        pipeline->shaderProgram == nullptr) {
        return nullptr;
    }

    auto &deviceState = metal::deviceState(device);
    auto &programState = metal::programState(pipeline->shaderProgram.get());
    auto &pipelineState = metal::pipelineState(pipeline.get());
    if (deviceState.device == nullptr ||
        programState.computeFunction == nullptr) {
        return nullptr;
    }

    if (pipelineState.computePipelineState != nullptr) {
        return pipelineState.computePipelineState;
    }

    NS::Error *error = nullptr;
    pipelineState.computePipelineState =
        deviceState.device->newComputePipelineState(
            programState.computeFunction, &error);
    if (pipelineState.computePipelineState == nullptr) {
        std::string message = "Failed to create Metal compute pipeline";
        if (error != nullptr && error->localizedDescription() != nullptr) {
            message += ": ";
            message += error->localizedDescription()->utf8String();
        }
        throw std::runtime_error(message);
    }

    return pipelineState.computePipelineState;
}

void uploadComputeUniformBuffers(const std::shared_ptr<Pipeline> &pipeline,
                                 MTL::ComputeCommandEncoder *encoder,
                                 MTL::Device *device) {
    if (pipeline == nullptr || encoder == nullptr || device == nullptr ||
        pipeline->shaderProgram == nullptr) {
        return;
    }

    auto &programState = metal::programState(pipeline->shaderProgram.get());
    auto &pipelineState = metal::pipelineState(pipeline.get());

    for (const auto &binding : programState.bindings) {
        if (!binding.computeStage) {
            continue;
        }

        uint32_t key = metal::stageBindingKey(
            binding.index, metal::MetalProgramStage::Compute);
        auto shaderBufferIt = pipelineState.shaderBuffers.find(key);
        if (shaderBufferIt != pipelineState.shaderBuffers.end() &&
            shaderBufferIt->second != nullptr) {
            auto &bufferState =
                metal::bufferState(shaderBufferIt->second.get());
            if (bufferState.buffer == nullptr) {
                throw std::runtime_error(
                    "Metal shader buffer is not initialized");
            }
            encoder->setBuffer(bufferState.buffer, 0, binding.index);
            continue;
        }
        auto &bytes = pipelineState.uniformData[key];

        size_t requiredSize = 0;
        auto bindingSizeIt = programState.bindingSize.find(key);
        if (bindingSizeIt != programState.bindingSize.end()) {
            requiredSize = bindingSizeIt->second;
        }
        if (bytes.size() < requiredSize) {
            bytes.resize(requiredSize, 0);
        }
        if (bytes.empty()) {
            continue;
        }

        if (bytes.size() <= 4096) {
            encoder->setBytes(bytes.data(), bytes.size(), binding.index);
            continue;
        }

        MTL::Buffer *inlineBuffer =
            device->newBuffer(bytes.data(),
                              static_cast<NS::UInteger>(alignUp(
                                  bytes.size(), static_cast<size_t>(16))),
                              MTL::ResourceStorageModeShared);
        if (inlineBuffer == nullptr) {
            throw std::runtime_error(
                "Failed to allocate Metal compute uniform buffer");
        }
        encoder->setBuffer(inlineBuffer, 0, binding.index);
        inlineBuffer->release();
    }
}

void bindComputeTextures(const std::shared_ptr<Pipeline> &pipeline,
                         MTL::ComputeCommandEncoder *encoder,
                         MTL::Device *device) {
    if (pipeline == nullptr || encoder == nullptr || device == nullptr) {
        return;
    }

    auto &pipelineState = metal::pipelineState(pipeline.get());
    if (pipelineState.textureArgumentBuffer != nullptr) {
        encoder->setBuffer(pipelineState.textureArgumentBuffer, 0,
                           pipelineState.textureArgumentBufferIndex);
        for (const auto &texture : pipelineState.textureArgumentTextures) {
            if (texture == nullptr) {
                continue;
            }
            auto &textureState = metal::textureState(texture.get());
            encoder->useResource(textureState.texture, MTL::ResourceUsageRead);
        }
    }
    std::array<MTL::Texture *, 64> desiredTextures{};
    std::array<MTL::SamplerState *, 16> desiredSamplers{};
    desiredTextures.fill(nullptr);
    desiredSamplers.fill(nullptr);

    for (const auto &pair : pipelineState.texturesByUnit) {
        int unit = pair.first;
        const auto &texture = pair.second;
        if (unit < 0 || unit >= static_cast<int>(desiredTextures.size()) ||
            texture == nullptr) {
            continue;
        }
        auto &textureState = metal::textureState(texture.get());
        if (textureState.texture == nullptr) {
            continue;
        }
        desiredTextures[static_cast<size_t>(unit)] = textureState.texture;
        if (unit < static_cast<int>(desiredSamplers.size())) {
            if (textureState.sampler == nullptr) {
                metal::rebuildTextureSampler(texture.get(), device);
            }
            desiredSamplers[static_cast<size_t>(unit)] = textureState.sampler;
        }
    }

    if (pipeline->shaderProgram != nullptr) {
        auto &programState = metal::programState(pipeline->shaderProgram.get());
        for (const auto &binding : programState.textureTypesByBinding) {
            int unit = binding.first;
            if (unit < 0 || unit >= static_cast<int>(desiredTextures.size())) {
                continue;
            }
            size_t unitIndex = static_cast<size_t>(unit);
            if (desiredTextures[unitIndex] != nullptr) {
                continue;
            }
            auto fallback = fallbackTextureForType(binding.second);
            if (fallback == nullptr) {
                continue;
            }
            auto &fallbackState = metal::textureState(fallback.get());
            if (fallbackState.texture == nullptr) {
                continue;
            }
            desiredTextures[unitIndex] = fallbackState.texture;
            if (unitIndex < desiredSamplers.size()) {
                if (fallbackState.sampler == nullptr) {
                    metal::rebuildTextureSampler(fallback.get(), device);
                }
                desiredSamplers[unitIndex] = fallbackState.sampler;
            }
        }
    }

    for (size_t unit = 0; unit < desiredTextures.size(); ++unit) {
        encoder->setTexture(desiredTextures[unit],
                            static_cast<NS::UInteger>(unit));
    }
    for (size_t unit = 0; unit < desiredSamplers.size(); ++unit) {
        encoder->setSamplerState(desiredSamplers[unit],
                                 static_cast<NS::UInteger>(unit));
    }
}

void ensureRenderEncoder(CommandBuffer *commandBuffer, Device *device,
                         const std::shared_ptr<Framebuffer> &framebuffer,
                         const std::shared_ptr<Pipeline> &boundPipeline,
                         const float clearColorValue[4],
                         float clearDepthValue) {
    if (commandBuffer == nullptr) {
        return;
    }

    auto &state = metal::commandBufferState(commandBuffer);
    if (device == nullptr || framebuffer == nullptr ||
        boundPipeline == nullptr) {
        return;
    }

    auto &deviceState = metal::deviceState(device);
    if (deviceState.queue == nullptr || deviceState.device == nullptr) {
        throw std::runtime_error("Metal device queue is not initialized");
    }
    if (state.passDescriptor == nullptr) {
        return;
    }
    if (state.commandBuffer == nullptr) {
        state.commandBuffer = deviceState.queue->commandBuffer();
    }

    uint32_t requiredColors = requiredColorOutputs(boundPipeline);
    const int drawLimit = framebuffer->getDrawBufferCount();
    if (drawLimit >= 0) {
        requiredColors =
            std::min(requiredColors, static_cast<uint32_t>(drawLimit));
    }
    auto framebufferColors = collectColorAttachments(framebuffer);
    uint32_t actualColorCount = static_cast<uint32_t>(framebufferColors.size());

    int fbWidth = framebuffer->width;
    int fbHeight = framebuffer->height;
    if (framebuffer->isDefaultFramebuffer) {
        fbWidth = std::max(1, deviceState.drawableWidth);
        fbHeight = std::max(1, deviceState.drawableHeight);
        ensureDefaultAuxiliaryTextures(device, fbWidth, fbHeight);
    }

    uint32_t targetColorCount = actualColorCount;
    if (framebuffer->isDefaultFramebuffer) {
        targetColorCount = std::max(requiredColors, targetColorCount);
        targetColorCount = std::max<uint32_t>(1, targetColorCount);
    }
    targetColorCount = std::min<uint32_t>(8, targetColorCount);

    for (uint32_t i = 0; i < 8; ++i) {
        auto *attachment = state.passDescriptor->colorAttachments()->object(i);
        if (attachment == nullptr) {
            continue;
        }
        MTL::Texture *targetTexture = nullptr;
        MTL::StoreAction storeAction = MTL::StoreActionDontCare;

        if (i < targetColorCount) {
            if (!framebuffer->isDefaultFramebuffer) {
                if (i < framebufferColors.size() &&
                    framebufferColors[i] != nullptr) {
                    auto &textureState =
                        metal::textureState(framebufferColors[i].get());
                    targetTexture = textureState.texture;
                    storeAction = MTL::StoreActionStore;
                }
            } else if (i == 0 && state.drawable != nullptr) {
                targetTexture = state.drawable->texture();
                storeAction = MTL::StoreActionStore;
            } else if (deviceState.brightTexture != nullptr) {
                auto &brightState =
                    metal::textureState(deviceState.brightTexture.get());
                targetTexture = brightState.texture;
            }
        }

        attachment->setTexture(targetTexture);
        attachment->setResolveTexture(nullptr);
        attachment->setStoreAction(storeAction);
        if (targetTexture == nullptr) {
            attachment->setLoadAction(MTL::LoadActionDontCare);
        }
    }

    if (state.encoder == nullptr) {
        configureColorAttachmentForClear(state.passDescriptor, targetColorCount,
                                         clearColorValue,
                                         state.clearColorPending);
        configureDepthAttachmentForClear(state.passDescriptor, clearDepthValue,
                                         state.clearDepthPending);
    }

    std::array<MTL::PixelFormat, 8> colorFormats{};
    colorFormats.fill(MTL::PixelFormatInvalid);
    uint32_t colorCount = 0;
    uint32_t sampleCount = 1;

    for (uint32_t i = 0; i < targetColorCount; ++i) {
        auto *attachment = state.passDescriptor->colorAttachments()->object(i);
        if (attachment == nullptr || attachment->texture() == nullptr) {
            continue;
        }
        colorFormats[i] = attachment->texture()->pixelFormat();
        colorCount = std::max(colorCount, i + 1);
        sampleCount = std::max<uint32_t>(
            sampleCount,
            static_cast<uint32_t>(attachment->texture()->sampleCount()));
    }

    MTL::PixelFormat depthFormat = MTL::PixelFormatInvalid;
    MTL::PixelFormat stencilFormat = MTL::PixelFormatInvalid;
    if (state.passDescriptor->depthAttachment() != nullptr &&
        state.passDescriptor->depthAttachment()->texture() != nullptr) {
        depthFormat =
            state.passDescriptor->depthAttachment()->texture()->pixelFormat();
        sampleCount = std::max<uint32_t>(
            sampleCount,
            static_cast<uint32_t>(state.passDescriptor->depthAttachment()
                                      ->texture()
                                      ->sampleCount()));
    }
    if (state.passDescriptor->stencilAttachment() != nullptr &&
        state.passDescriptor->stencilAttachment()->texture() != nullptr) {
        stencilFormat =
            state.passDescriptor->stencilAttachment()->texture()->pixelFormat();
    }

    if (state.encoder == nullptr) {
        state.encoder =
            state.commandBuffer->renderCommandEncoder(state.passDescriptor);
        if (state.encoder == nullptr) {
            throw std::runtime_error(
                "Failed to create Metal render command encoder");
        }

        state.clearColorPending = false;
        state.clearDepthPending = false;
    }

    MTL::RenderPipelineState *renderPipelineState =
        getRenderPipelineState(device, boundPipeline, colorFormats, colorCount,
                               depthFormat, stencilFormat, sampleCount);
    if (renderPipelineState == nullptr) {
        throw std::runtime_error("Metal render pipeline state creation failed");
    }

    auto &pipelineState = metal::pipelineState(boundPipeline.get());
    state.encoder->setRenderPipelineState(renderPipelineState);
    if (pipelineState.depthStencilState != nullptr) {
        state.encoder->setDepthStencilState(pipelineState.depthStencilState);
    }
    state.encoder->setCullMode(pipelineState.cullMode);
    state.encoder->setFrontFacingWinding(pipelineState.frontFace);
    state.encoder->setTriangleFillMode(pipelineState.fillMode);
    if (pipelineState.polygonOffsetEnabled) {
        state.encoder->setDepthBias(pipelineState.polygonOffsetUnits,
                                    pipelineState.polygonOffsetFactor, 0.0f);
    } else {
        state.encoder->setDepthBias(0.0f, 0.0f, 0.0f);
    }

    int viewportX = std::max(0, pipelineState.viewportX);
    int viewportY = std::max(0, pipelineState.viewportY);
    int viewportW =
        pipelineState.viewportWidth > 0 ? pipelineState.viewportWidth : fbWidth;
    int viewportH = pipelineState.viewportHeight > 0
                        ? pipelineState.viewportHeight
                        : fbHeight;
    viewportW =
        std::max(1, std::min(viewportW, std::max(1, fbWidth - viewportX)));
    viewportH =
        std::max(1, std::min(viewportH, std::max(1, fbHeight - viewportY)));

    MTL::Viewport viewport{static_cast<double>(viewportX),
                           static_cast<double>(viewportY),
                           static_cast<double>(viewportW),
                           static_cast<double>(viewportH),
                           0.0,
                           1.0};
    state.encoder->setViewport(viewport);

    MTL::ScissorRect scissor{static_cast<NS::UInteger>(viewportX),
                             static_cast<NS::UInteger>(viewportY),
                             static_cast<NS::UInteger>(std::max(1, viewportW)),
                             static_cast<NS::UInteger>(std::max(1, viewportH))};
    state.encoder->setScissorRect(scissor);

    uploadUniformBuffers(boundPipeline, state.encoder, deviceState.device);
    bindTextures(commandBuffer, boundPipeline, state.encoder,
                 deviceState.device);
}

} // namespace
#endif

std::shared_ptr<CommandBuffer> Device::acquireCommandBuffer() {
    auto commandBuffer = std::make_shared<CommandBuffer>();
    commandBuffer->device = this;

#ifdef VULKAN
    auto &commandBufferState = vulkan::commandBufferState(commandBuffer.get());
    auto &deviceState = vulkan::deviceState(this);

    VkCommandBufferAllocateInfo allocateInfo{};
    allocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocateInfo.commandPool = deviceState.graphicsPool;
    allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocateInfo.commandBufferCount = 1;

    VULKAN_GUARD(vkAllocateCommandBuffers(deviceState.device, &allocateInfo,
                                          &commandBufferState.commandBuffer),
                 "Failed to allocate command buffer");
    commandBufferState.device = deviceState.device;
    commandBufferState.commandPool = deviceState.graphicsPool;
#endif

    return commandBuffer;
}

void CommandBuffer::start() {
    swapchainAcquireMs = 0.0;
    boundPipeline = nullptr;
    boundDrawingState = nullptr;
    renderPass = nullptr;
    framebuffer = nullptr;
    hasCustomScissor = false;
#ifdef OPENGL
    glDisable(GL_SCISSOR_TEST);
#endif
#if defined(METAL)
    auto &state = metal::commandBufferState(this);
    for (size_t i = 0; i < state.inFlightCommandBuffers.size();) {
        auto *buffer = state.inFlightCommandBuffers[i];
        if (buffer->status() < MTL::CommandBufferStatusCompleted) {
            ++i;
            continue;
        }
        if (buffer->status() == MTL::CommandBufferStatusError) {
            auto *error = buffer->error();
            const char *description =
                error != nullptr && error->localizedDescription() != nullptr
                    ? error->localizedDescription()->utf8String()
                    : "Unknown Metal command buffer error";
            detail::log(LogLevel::Error,
                        std::string("Metal GPU command failed: ") +
                            description);
        }
        buffer->release();
        state.inFlightCommandBuffers.erase(
            state.inFlightCommandBuffers.begin() + i);
        state.inFlightResources.erase(state.inFlightResources.begin() + i);
    }
    if (state.inFlightCommandBuffers.size() >= 3) {
        auto *oldest = state.inFlightCommandBuffers.front();
        oldest->waitUntilCompleted();
        if (oldest->status() == MTL::CommandBufferStatusError) {
            auto *error = oldest->error();
            const char *description =
                error != nullptr && error->localizedDescription() != nullptr
                    ? error->localizedDescription()->utf8String()
                    : "Unknown Metal command buffer error";
            detail::log(LogLevel::Error,
                        std::string("Metal GPU command failed: ") +
                            description);
        }
        oldest->release();
        state.inFlightCommandBuffers.erase(
            state.inFlightCommandBuffers.begin());
        state.inFlightResources.erase(state.inFlightResources.begin());
    }
    if (state.autoreleasePool != nullptr) {
        state.autoreleasePool->release();
    }
    state.autoreleasePool = NS::AutoreleasePool::alloc()->init();
    state.commandBuffer = nullptr;
    state.encoder = nullptr;
    state.computeEncoder = nullptr;
    if (state.passDescriptor != nullptr) {
        state.passDescriptor->release();
    }
    state.passDescriptor = nullptr;
    state.drawable = nullptr;
    state.boundVertexTextures.fill(nullptr);
    state.boundFragmentTextures.fill(nullptr);
    state.boundVertexSamplers.fill(nullptr);
    state.boundFragmentSamplers.fill(nullptr);
    state.textureBindingsInitialized = false;
    state.needsPresent = false;
    state.hasDraw = false;
    state.clearColorPending = false;
    state.clearDepthPending = false;
#elif VULKAN
    auto device = this->device;
    auto &state = vulkan::commandBufferState(this);
    auto &deviceState = vulkan::deviceState(device);

    if (state.imageAvailableSemaphore == VK_NULL_HANDLE) {
        VkSemaphoreCreateInfo semaphoreInfo{};
        semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        VULKAN_GUARD(vkCreateSemaphore(deviceState.device, &semaphoreInfo,
                                       nullptr, &state.imageAvailableSemaphore),
                     "Failed to create Vulkan image available semaphore");
    }

    if (state.inFlightFence == VK_NULL_HANDLE) {
        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VULKAN_GUARD(vkCreateFence(deviceState.device, &fenceInfo, nullptr,
                                   &state.inFlightFence),
                     "Failed to create Vulkan in-flight fence");
    }

    if (state.inFlightFence != VK_NULL_HANDLE && state.submitted) {
        VULKAN_GUARD(vkWaitForFences(deviceState.device, 1,
                                     &state.inFlightFence, VK_TRUE, UINT64_MAX),
                     "Failed waiting for Vulkan command buffer fence");
        state.submitted = false;
    }

    if (state.commandBuffer == VK_NULL_HANDLE) {
        throw std::runtime_error(
            "Vulkan command buffer is not initialized before start");
    }

    VULKAN_GUARD(vkResetFences(deviceState.device, 1, &state.inFlightFence),
                 "Failed to reset Vulkan in-flight fence");

    state.retainedResources.clear();
    vulkan::resetTransientResources(state);

    VULKAN_GUARD(vkResetCommandBuffer(state.commandBuffer, 0),
                 "Failed to reset Vulkan command buffer");

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    VULKAN_GUARD(vkBeginCommandBuffer(state.commandBuffer, &beginInfo),
                 "Failed to begin Vulkan command buffer");

    state.recording = true;
    state.rendering = false;
    state.needsPresent = false;
    state.imageAcquired = false;
    state.imageIndex = UINT32_MAX;
    state.activePipeline = nullptr;
    state.boundPipeline = VK_NULL_HANDLE;
    state.boundPipelineLayout = VK_NULL_HANDLE;

#endif
}

void Device::submitCommandBuffer(
    [[maybe_unused]] const std::shared_ptr<CommandBuffer> &commandBuffer) {}

void CommandBuffer::beginPass(std::shared_ptr<RenderPass> newRenderPass) {
    if (newRenderPass == nullptr) {
        throw std::runtime_error(
            "Cannot begin a command buffer pass without a render pass");
    }
    if (newRenderPass->framebuffer == nullptr) {
        throw std::runtime_error(
            "Render pass must have a framebuffer before beginPass");
    }

#ifdef VULKAN
    auto &state = vulkan::commandBufferState(this);
    if (!state.recording) {
        throw std::runtime_error(
            "Vulkan command buffer is not recording before beginPass");
    }
    if (!newRenderPass->framebuffer->getStatus()) {
        throw std::runtime_error("Cannot begin an incomplete Vulkan framebuffer");
    }
    if (state.rendering) {
        endPass();
    }
#endif

    renderPass = std::move(newRenderPass);
    framebuffer = renderPass->framebuffer;

#ifdef VULKAN
    for (const auto &attachment : framebuffer->attachments) {
        state.retain(attachment.texture);
    }
#endif

#ifdef OPENGL
    framebuffer->bind();
#elif defined(METAL)
    if (device == nullptr) {
        throw std::runtime_error("Metal command buffer has no device");
    }

    auto &deviceState = metal::deviceState(device);
    if (deviceState.device == nullptr || deviceState.queue == nullptr) {
        throw std::runtime_error("Metal device queue is not initialized");
    }

    auto &state = metal::commandBufferState(this);
    endPass();

    if (state.commandBuffer == nullptr) {
        state.commandBuffer = deviceState.queue->commandBuffer();
    }

    if (state.passDescriptor != nullptr) {
        state.passDescriptor->release();
        state.passDescriptor = nullptr;
    }
    state.passDescriptor =
        MTL::RenderPassDescriptor::renderPassDescriptor()->copy();
    state.hasDraw = false;

    if (framebuffer->isDefaultFramebuffer) {
        if (deviceState.context == nullptr) {
            throw std::runtime_error("Metal device context is missing");
        }
        int fbWidth = 0;
        int fbHeight = 0;
        SDL_GetWindowSizeInPixels(deviceState.context->getWindow(), &fbWidth,
                                  &fbHeight);
#ifdef __APPLE__
        queryMetalDrawableSizeFromView(
            deviceState.context->getMetalTargetView(), fbWidth, fbHeight,
            &fbWidth, &fbHeight);
        updateMetalLayerFrameFromView(
            device, deviceState.context->getMetalTargetView());
#endif
        fbWidth = std::max(1, fbWidth);
        fbHeight = std::max(1, fbHeight);

        updateLayerDrawableSize(device, fbWidth, fbHeight);
        ensureDefaultAuxiliaryTextures(device, fbWidth, fbHeight);

        auto &contextState = metal::contextState(deviceState.context);
        deviceState.drawable = contextState.layer->nextDrawable();
        state.drawable = deviceState.drawable;
        if (deviceState.drawable == nullptr) {
            state.passDescriptor->release();
            state.passDescriptor = nullptr;
            state.commandBuffer = nullptr;
            state.needsPresent = false;
            return;
        }
        deviceState.drawableWidth = fbWidth;
        deviceState.drawableHeight = fbHeight;
        framebuffer->width = fbWidth;
        framebuffer->height = fbHeight;

        auto *color0 = state.passDescriptor->colorAttachments()->object(0);
        color0->setTexture(deviceState.drawable->texture());
        color0->setStoreAction(MTL::StoreActionStore);

        if (deviceState.depthTexture != nullptr) {
            auto &depthState =
                metal::textureState(deviceState.depthTexture.get());
            auto *depthAttachment = state.passDescriptor->depthAttachment();
            depthAttachment->setTexture(depthState.texture);
            depthAttachment->setStoreAction(MTL::StoreActionStore);
            if (depthState.format == TextureFormat::Depth24Stencil8) {
                auto *stencilAttachment =
                    state.passDescriptor->stencilAttachment();
                stencilAttachment->setTexture(depthState.texture);
                stencilAttachment->setStoreAction(MTL::StoreActionStore);
            }
        }

        state.needsPresent = true;
    } else {
        std::vector<std::shared_ptr<Texture>> colors =
            collectColorAttachments(framebuffer);
        for (size_t i = 0; i < colors.size() && i < 8; ++i) {
            auto *attachment =
                state.passDescriptor->colorAttachments()->object(i);
            auto &textureState = metal::textureState(colors[i].get());
            attachment->setTexture(textureState.texture);
            attachment->setStoreAction(MTL::StoreActionStore);
        }

        auto depthTexture = collectDepthAttachment(framebuffer);
        if (depthTexture != nullptr) {
            auto *depthAttachment = state.passDescriptor->depthAttachment();
            auto &depthState = metal::textureState(depthTexture.get());
            depthAttachment->setTexture(depthState.texture);
            depthAttachment->setStoreAction(MTL::StoreActionStore);
        }

        auto stencilTexture = collectStencilAttachment(framebuffer);
        if (stencilTexture != nullptr) {
            auto *stencilAttachment = state.passDescriptor->stencilAttachment();
            auto &stencilState = metal::textureState(stencilTexture.get());
            stencilAttachment->setTexture(stencilState.texture);
            stencilAttachment->setStoreAction(MTL::StoreActionStore);
        }
    }

    configureColorAttachmentForClear(state.passDescriptor, 8, clearColorValue,
                                     state.clearColorPending);
    configureDepthAttachmentForClear(state.passDescriptor, clearDepthValue,
                                     state.clearDepthPending);

    state.clearColorPending = false;
    state.clearDepthPending = false;
#elif VULKAN
    auto &deviceState = vulkan::deviceState(device);
    auto &contextState = vulkan::contextState(device->context.get());

    auto transitionImage =
        [&](vulkan::TextureState &textureState, VkImageLayout newLayout,
            VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
            if (textureState.layout == newLayout) {
                return;
            }

            VkImageMemoryBarrier2 barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;

            if (textureState.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
                barrier.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
                barrier.srcAccessMask = 0;
            } else {
                barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;

                barrier.srcAccessMask =
                    VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            }

            barrier.dstStageMask = dstStage;
            barrier.dstAccessMask = dstAccess;

            barrier.oldLayout = textureState.layout;

            barrier.newLayout = newLayout;

            barrier.image = textureState.image;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

            barrier.subresourceRange.aspectMask = textureState.aspectMask;

            barrier.subresourceRange.baseMipLevel = 0;

            barrier.subresourceRange.levelCount = textureState.mipLevels;

            barrier.subresourceRange.baseArrayLayer = 0;

            barrier.subresourceRange.layerCount = textureState.arrayLayers;

            VkDependencyInfo dependency{};
            dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;

            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &barrier;

            vkCmdPipelineBarrier2(state.commandBuffer, &dependency);

            textureState.layout = newLayout;
        };

    if (framebuffer->isDefaultFramebuffer) {
        if (!state.imageAcquired) {
            VkSurfaceCapabilitiesKHR capabilities{};
            if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
                    deviceState.physicalDeviceInfo.device, contextState.surface,
                    &capabilities) == VK_SUCCESS) {
                VkExtent2D extent = capabilities.currentExtent;
                if (extent.width == UINT32_MAX) {
                    int width = 0;
                    int height = 0;
                    SDL_GetWindowSizeInPixels(device->context->getWindow(),
                                             &width, &height);
                    if (width > 0 && height > 0) {
                        extent.width = std::clamp(
                            static_cast<uint32_t>(width),
                            capabilities.minImageExtent.width,
                            capabilities.maxImageExtent.width);
                        extent.height = std::clamp(
                            static_cast<uint32_t>(height),
                            capabilities.minImageExtent.height,
                            capabilities.maxImageExtent.height);
                    } else {
                        extent = {};
                    }
                }
                if (extent.width > 0 && extent.height > 0 &&
                    (extent.width != contextState.swapchainExtent.width ||
                     extent.height != contextState.swapchainExtent.height)) {
                    vulkan::recreateSwapchain(device->context.get(),
                                             deviceState);
                }
            }
            const auto acquireImage = [&] {
                const auto started = std::chrono::steady_clock::now();
                const VkResult result = vkAcquireNextImageKHR(
                    deviceState.device, contextState.swapchain, UINT64_MAX,
                    state.imageAvailableSemaphore, VK_NULL_HANDLE,
                    &state.imageIndex);
                swapchainAcquireMs += std::chrono::duration<double, std::milli>(
                                          std::chrono::steady_clock::now() - started)
                                          .count();
                return result;
            };
            VkResult result = acquireImage();
            if (result == VK_ERROR_OUT_OF_DATE_KHR) {
                if (!vulkan::recreateSwapchain(device->context.get(),
                                               deviceState)) {
                    throw std::runtime_error("Vulkan swapchain is unavailable");
                }
                result = acquireImage();
            }
            if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
                throw std::runtime_error("Failed to acquire next Vulkan image");
            }
            state.imageAcquired = true;
            contextState.currentSwapchainImageIndex = state.imageIndex;
        }
        if (state.imageIndex == UINT32_MAX) {
            throw std::runtime_error("No Vulkan swapchain image acquired "
                                     "before default framebuffer pass");
        }

        framebuffer->width =
            static_cast<int>(contextState.swapchainExtent.width);

        framebuffer->height =
            static_cast<int>(contextState.swapchainExtent.height);

        VkImage image = contextState.swapchainImages[state.imageIndex];

        VkImageView imageView =
            contextState.swapchainImageViews[state.imageIndex];

        VkImageLayout oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (state.imageIndex < contextState.swapchainImageLayouts.size()) {

            oldLayout = contextState.swapchainImageLayouts[state.imageIndex];
        }

        if (oldLayout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {

            VkImageMemoryBarrier2 barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;

            if (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
                barrier.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
                barrier.srcAccessMask = 0;
            } else {
                barrier.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
                barrier.srcAccessMask = 0;
            }

            barrier.dstStageMask =
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;

            barrier.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;

            barrier.oldLayout = oldLayout;

            barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

            barrier.image = image;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

            barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

            barrier.subresourceRange.baseMipLevel = 0;
            barrier.subresourceRange.levelCount = 1;

            barrier.subresourceRange.baseArrayLayer = 0;
            barrier.subresourceRange.layerCount = 1;

            VkDependencyInfo dependency{};
            dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;

            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &barrier;

            vkCmdPipelineBarrier2(state.commandBuffer, &dependency);

            if (state.imageIndex < contextState.swapchainImageLayouts.size()) {

                contextState.swapchainImageLayouts[state.imageIndex] =
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            }
        }

        VkRenderingAttachmentInfo colorAttachment{};
        colorAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;

        colorAttachment.imageView = imageView;

        colorAttachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        colorAttachment.loadOp = state.clearColorPending
                                     ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                     : VK_ATTACHMENT_LOAD_OP_LOAD;

        colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        colorAttachment.clearValue.color = {
            {clearColorValue[0], clearColorValue[1], clearColorValue[2],
             clearColorValue[3]}};

        VkRenderingAttachmentInfo depthAttachment{};
        VkRenderingAttachmentInfo *depthAttachmentPointer = nullptr;
        if (deviceState.defaultDepthTexture != nullptr) {
            auto &depthState =
                vulkan::textureState(deviceState.defaultDepthTexture.get());
            vulkan::transitionTexture(state.commandBuffer, depthState,
                                      VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
            depthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            depthAttachment.imageView = depthState.imageView;
            depthAttachment.imageLayout =
                VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
            depthAttachment.loadOp = state.clearDepthPending
                                         ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                         : VK_ATTACHMENT_LOAD_OP_LOAD;
            depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            depthAttachment.clearValue.depthStencil = {clearDepthValue, 0};
            depthAttachmentPointer = &depthAttachment;
        }

        VkRenderingInfo renderingInfo{};
        renderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;

        renderingInfo.renderArea.offset = {0, 0};

        renderingInfo.renderArea.extent = contextState.swapchainExtent;

        renderingInfo.layerCount = 1;

        renderingInfo.colorAttachmentCount = 1;
        renderingInfo.pColorAttachments = &colorAttachment;

        renderingInfo.pDepthAttachment = depthAttachmentPointer;

        renderingInfo.pStencilAttachment = nullptr;

        vkCmdBeginRendering(state.commandBuffer, &renderingInfo);

        state.needsPresent = true;
    } else {
        std::vector<VkRenderingAttachmentInfo> colorAttachments;

        VkRenderingAttachmentInfo depthAttachment{};
        VkRenderingAttachmentInfo stencilAttachment{};

        bool hasDepth = false;
        bool hasStencil = false;

        const int drawLimit = framebuffer->getDrawBufferCount();

        int colorIndex = 0;

        for (const auto &attachment : framebuffer->attachments) {

            if (attachment.texture == nullptr) {
                continue;
            }

            auto &textureState = vulkan::textureState(attachment.texture.get());

            switch (attachment.type) {
            case Attachment::Type::Color: {
                if (framebuffer->colorBufferDisabled) {
                    ++colorIndex;
                    continue;
                }

                if (drawLimit >= 0 && colorIndex >= drawLimit) {
                    ++colorIndex;
                    continue;
                }

                transitionImage(textureState,
                                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

                VkRenderingAttachmentInfo info{};
                info.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;

                info.imageView = textureState.imageView;

                info.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

                info.loadOp = state.clearColorPending
                                  ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                  : VK_ATTACHMENT_LOAD_OP_LOAD;

                info.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

                info.clearValue.color = {
                    {clearColorValue[0], clearColorValue[1], clearColorValue[2],
                     clearColorValue[3]}};

                colorAttachments.push_back(info);

                ++colorIndex;
                break;
            }

            case Attachment::Type::Depth: {
                transitionImage(
                    textureState, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

                depthAttachment = {};
                depthAttachment.sType =
                    VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;

                depthAttachment.imageView = textureState.imageView;

                depthAttachment.imageLayout =
                    VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;

                depthAttachment.loadOp = state.clearDepthPending
                                             ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                             : VK_ATTACHMENT_LOAD_OP_LOAD;

                depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

                depthAttachment.clearValue.depthStencil = {clearDepthValue, 0};

                hasDepth = true;
                break;
            }

            case Attachment::Type::Stencil: {
                transitionImage(
                    textureState, VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

                stencilAttachment = {};
                stencilAttachment.sType =
                    VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;

                stencilAttachment.imageView = textureState.imageView;

                stencilAttachment.imageLayout =
                    VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL;

                stencilAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;

                stencilAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

                stencilAttachment.clearValue.depthStencil = {1.0f, 0};

                hasStencil = true;
                break;
            }

            case Attachment::Type::DepthStencil: {
                transitionImage(
                    textureState,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

                depthAttachment = {};
                depthAttachment.sType =
                    VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;

                depthAttachment.imageView = textureState.imageView;

                depthAttachment.imageLayout =
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

                depthAttachment.loadOp = state.clearDepthPending
                                             ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                             : VK_ATTACHMENT_LOAD_OP_LOAD;

                depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

                depthAttachment.clearValue.depthStencil = {clearDepthValue, 0};

                stencilAttachment = depthAttachment;

                hasDepth = true;
                hasStencil = true;

                break;
            }

            default:
                break;
            }
        }

        VkRenderingInfo renderingInfo{};
        renderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;

        renderingInfo.renderArea.offset = {0, 0};

        renderingInfo.renderArea.extent = {
            static_cast<uint32_t>(std::max(framebuffer->width, 1)),

            static_cast<uint32_t>(std::max(framebuffer->height, 1))};

        renderingInfo.layerCount = 1;

        renderingInfo.colorAttachmentCount =
            static_cast<uint32_t>(colorAttachments.size());

        renderingInfo.pColorAttachments =
            colorAttachments.empty() ? nullptr : colorAttachments.data();

        renderingInfo.pDepthAttachment = hasDepth ? &depthAttachment : nullptr;

        renderingInfo.pStencilAttachment =
            hasStencil ? &stencilAttachment : nullptr;

        vkCmdBeginRendering(state.commandBuffer, &renderingInfo);
    }

    state.clearColorPending = false;
    state.clearDepthPending = false;

    VkViewport viewport{};
    viewport.x = 0.0f;
    viewport.y = 0.0f;
    viewport.width = static_cast<float>(framebuffer->width);
    viewport.height = static_cast<float>(framebuffer->height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;

    vkCmdSetViewport(state.commandBuffer, 0, 1, &viewport);

    VkRect2D scissor{};
    scissor.offset = {0, 0};

    if (framebuffer->isDefaultFramebuffer) {
        scissor.extent = contextState.swapchainExtent;
    } else {
        scissor.extent = {
            static_cast<uint32_t>(std::max(framebuffer->width, 1)),
            static_cast<uint32_t>(std::max(framebuffer->height, 1))};
    }

    vkCmdSetScissor(state.commandBuffer, 0, 1, &scissor);

    state.rendering = true;

#endif
}

void CommandBuffer::beginSampled(
    [[maybe_unused]] const std::shared_ptr<Framebuffer> &readFramebuffer,
    [[maybe_unused]] const std::shared_ptr<Framebuffer> &writeFramebuffer) {
    if (writeFramebuffer != nullptr) {
        writeFramebuffer->bindForDraw();
    }
    if (readFramebuffer != nullptr) {
        readFramebuffer->bindForRead();
    }
}

void CommandBuffer::endPass() {
#if defined(METAL)
    auto &state = metal::commandBufferState(this);
    if (state.computeEncoder != nullptr) {
        state.computeEncoder->endEncoding();
        state.computeEncoder = nullptr;
    }
    if (state.encoder == nullptr && state.commandBuffer != nullptr &&
        state.passDescriptor != nullptr) {
        state.encoder =
            state.commandBuffer->renderCommandEncoder(state.passDescriptor);
        if (state.encoder == nullptr) {
            throw std::runtime_error(
                "Failed to create Metal render command encoder");
        }
    }
    if (state.encoder != nullptr) {
        state.encoder->endEncoding();
        state.encoder = nullptr;
        state.textureBindingsInitialized = false;
    }
    if (state.passDescriptor != nullptr) {
        state.passDescriptor->release();
        state.passDescriptor = nullptr;
    }
    state.textureBindingsInitialized = false;
    state.hasDraw = false;
#elif VULKAN
    auto &state = vulkan::commandBufferState(this);
    auto &contextState = vulkan::contextState(device->context.get());

    if (!state.recording) {
        throw std::runtime_error(
            "Vulkan command buffer is not recording before endPass");
    }

    if (!state.rendering) {
        throw std::runtime_error(
            "Vulkan command buffer is not rendering before endPass");
    }

    vkCmdEndRendering(state.commandBuffer);

    if (framebuffer != nullptr && !framebuffer->isDefaultFramebuffer) {
        for (const auto &attachment : framebuffer->attachments) {
            if (attachment.texture == nullptr) {
                continue;
            }
            auto &textureState = vulkan::textureState(attachment.texture.get());
            if (textureState.layout ==
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
                textureState.layout ==
                    VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL ||
                textureState.layout ==
                    VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL ||
                textureState.layout ==
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
                const VkImageLayout sampledLayout =
                    (textureState.aspectMask &
                     (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0
                        ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                        : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                vulkan::transitionTexture(state.commandBuffer, textureState,
                                          sampledLayout);
            }
        }
    }

    if (framebuffer == nullptr || !framebuffer->isDefaultFramebuffer ||
        !state.needsPresent) {
        state.rendering = false;
        renderPass = nullptr;
        framebuffer = nullptr;
        return;
    }

    VkImage image = contextState.swapchainImages[state.imageIndex];

    VkImageMemoryBarrier2 barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;

    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;

    barrier.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;

    barrier.dstStageMask = VK_PIPELINE_STAGE_2_NONE;

    barrier.dstAccessMask = 0;

    barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    barrier.image = image;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;

    VkDependencyInfo dependencyInfo{};
    dependencyInfo.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;

    dependencyInfo.imageMemoryBarrierCount = 1;
    dependencyInfo.pImageMemoryBarriers = &barrier;

    vkCmdPipelineBarrier2(state.commandBuffer, &dependencyInfo);

    if (state.imageIndex < contextState.swapchainImageLayouts.size()) {
        contextState.swapchainImageLayouts[state.imageIndex] =
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    }

    state.rendering = false;

    renderPass = nullptr;
    framebuffer = nullptr;
#endif
}

int CommandBuffer::getAndResetDrawCallCount() {
    int count = drawCallCount;
    drawCallCount = 0;
    return count;
}

void CommandBuffer::commit() {
#if defined(METAL)
    auto &state = metal::commandBufferState(this);
    if (state.commandBuffer == nullptr) {
        if (state.passDescriptor != nullptr) {
            state.passDescriptor->release();
            state.passDescriptor = nullptr;
        }
        if (state.autoreleasePool != nullptr) {
            state.autoreleasePool->release();
            state.autoreleasePool = nullptr;
        }
        state.textureBindingsInitialized = false;
        return;
    }

    endPass();

    if (state.needsPresent && state.drawable != nullptr) {
        state.commandBuffer->presentDrawable(state.drawable);
    }

    state.commandBuffer->retain();
    state.inFlightCommandBuffers.push_back(state.commandBuffer);
    state.inFlightResources.push_back(std::move(state.pendingResources));
    state.pendingResources.clear();
    state.commandBuffer->commit();
    state.commandBuffer = nullptr;
    state.passDescriptor = nullptr;
    state.drawable = nullptr;
    state.textureBindingsInitialized = false;
    state.needsPresent = false;
    state.hasDraw = false;
    if (state.autoreleasePool != nullptr) {
        state.autoreleasePool->release();
        state.autoreleasePool = nullptr;
    }
#elif VULKAN
    auto &state = vulkan::commandBufferState(this);
    auto &deviceState = vulkan::deviceState(device);
    auto &contextState = vulkan::contextState(device->context.get());

    if (!state.recording) {
        throw std::runtime_error(
            "Vulkan command buffer is not recording before commit");
    }

    if (state.rendering) {
        throw std::runtime_error(
            "Vulkan command buffer is still rendering before commit");
    }

    VULKAN_GUARD(vkEndCommandBuffer(state.commandBuffer),
                 "Failed to end Vulkan command buffer");

    state.recording = false;

    VkSemaphoreSubmitInfo waitSemaphoreInfo{};
    waitSemaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    waitSemaphoreInfo.semaphore = state.imageAvailableSemaphore;
    waitSemaphoreInfo.stageMask =
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;

    VkCommandBufferSubmitInfo commandInfo{};
    commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;

    commandInfo.commandBuffer = state.commandBuffer;

    VkSemaphoreSubmitInfo signalInfo{};
    signalInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;

    signalInfo.semaphore = state.needsPresent
                               ? contextState.renderFinishedSemaphores.at(
                                     state.imageIndex)
                               : VK_NULL_HANDLE;

    signalInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;

    VkSubmitInfo2 submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;

    submitInfo.waitSemaphoreInfoCount = state.imageAcquired ? 1u : 0u;
    submitInfo.pWaitSemaphoreInfos =
        state.imageAcquired ? &waitSemaphoreInfo : nullptr;

    submitInfo.commandBufferInfoCount = 1;
    submitInfo.pCommandBufferInfos = &commandInfo;

    submitInfo.signalSemaphoreInfoCount = state.needsPresent ? 1u : 0u;
    submitInfo.pSignalSemaphoreInfos =
        state.needsPresent ? &signalInfo : nullptr;

    VULKAN_GUARD(vkQueueSubmit2(deviceState.graphicsQueue, 1, &submitInfo,
                                state.inFlightFence),
                 "Failed to submit Vulkan command buffer");

    state.submitted = true;

    if (state.needsPresent) {
        VkPresentInfoKHR presentInfo{};
        presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        presentInfo.waitSemaphoreCount = 1;
        presentInfo.pWaitSemaphores = &signalInfo.semaphore;
        presentInfo.swapchainCount = 1;
        presentInfo.pSwapchains = &contextState.swapchain;
        presentInfo.pImageIndices = &state.imageIndex;

        VkResult result =
            vkQueuePresentKHR(deviceState.presentQueue, &presentInfo);
        if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
            vulkan::recreateSwapchain(device->context.get(), deviceState);
        } else if (result != VK_SUCCESS) {
            throw std::runtime_error(
                "Failed to present Vulkan swapchain image");
        }
    }
    state.imageAcquired = false;
    state.needsPresent = false;
    state.imageIndex = UINT32_MAX;
    contextState.currentSwapchainImageIndex = UINT32_MAX;
    device->frameCount++;
#endif
}

void CommandBuffer::waitForSubmittedWork() {
#ifdef METAL
    auto &state = metal::commandBufferState(this);
    for (auto *submitted : state.inFlightCommandBuffers) {
        submitted->waitUntilCompleted();
        if (submitted->status() == MTL::CommandBufferStatusError) {
            auto *error = submitted->error();
            const char *description =
                error != nullptr && error->localizedDescription() != nullptr
                    ? error->localizedDescription()->utf8String()
                    : "Unknown Metal command buffer error";
            detail::log(LogLevel::Error,
                        std::string("Metal GPU command failed: ") +
                            description);
        }
        submitted->release();
    }
    state.inFlightCommandBuffers.clear();
    state.inFlightResources.clear();
#elif defined(VULKAN)
    auto &state = vulkan::commandBufferState(this);
    if (state.inFlightFence == VK_NULL_HANDLE || !state.submitted) {
        return;
    }

    auto &deviceState = vulkan::deviceState(device);

    VULKAN_GUARD(vkWaitForFences(deviceState.device, 1, &state.inFlightFence,
                                 VK_TRUE, UINT64_MAX),
                 "Failed waiting for Vulkan submitted work");
    state.submitted = false;
#endif
}

void CommandBuffer::bindPipeline(const std::shared_ptr<Pipeline> &pipeline) {
    detail::require(pipeline != nullptr,
                    "CommandBuffer::bindPipeline requires a pipeline");
#ifdef METAL
    metal::pipelineState(pipeline.get()).suppressTextureReset = true;
#endif
    pipeline->bind();
    boundPipeline = pipeline;

#ifdef VULKAN
    auto &state = vulkan::commandBufferState(this);

    state.retain(pipeline);
    state.retain(pipeline->shaderProgram);
    state.activePipeline = pipeline.get();
#endif
}

void CommandBuffer::unbindPipeline() { boundPipeline = nullptr; }

void CommandBuffer::setScissor(int x, int y, int width, int height) {
    if (x < 0 || y < 0 || width <= 0 || height <= 0) {
        throw std::invalid_argument(
            "Scissor position must be non-negative and size must be positive");
    }

    hasCustomScissor = true;
    scissorX = x;
    scissorY = y;
    scissorWidth = width;
    scissorHeight = height;
    applyScissor();
}

void CommandBuffer::applyScissor() {
#ifdef OPENGL
    glEnable(GL_SCISSOR_TEST);
    glScissor(scissorX, scissorY, scissorWidth, scissorHeight);
#elif defined(METAL)
    auto &state = metal::commandBufferState(this);
    if (state.encoder != nullptr && framebuffer != nullptr) {
        const int framebufferWidth = std::max(framebuffer->width, 1);
        const int framebufferHeight = std::max(framebuffer->height, 1);
        const int effectiveX = std::clamp(scissorX, 0, framebufferWidth);
        const int effectiveY = std::clamp(scissorY, 0, framebufferHeight);
        MTL::ScissorRect scissor{
            static_cast<NS::UInteger>(effectiveX),
            static_cast<NS::UInteger>(effectiveY),
            static_cast<NS::UInteger>(
                std::clamp(scissorWidth, 0, framebufferWidth - effectiveX)),
            static_cast<NS::UInteger>(
                std::clamp(scissorHeight, 0, framebufferHeight - effectiveY))};
        state.encoder->setScissorRect(scissor);
    }
#elif defined(VULKAN)
    auto &state = vulkan::commandBufferState(this);
    if (state.rendering && framebuffer != nullptr) {
        const VkExtent2D renderExtent =
            vulkan::getRenderExtent(framebuffer, device);
        const int framebufferWidth = static_cast<int>(renderExtent.width);
        const int framebufferHeight = static_cast<int>(renderExtent.height);
        VkRect2D scissor{};
        scissor.offset = {std::clamp(scissorX, 0, framebufferWidth),
                          std::clamp(scissorY, 0, framebufferHeight)};
        scissor.extent = {
            static_cast<uint32_t>(std::clamp(
                scissorWidth, 0, framebufferWidth - scissor.offset.x)),
            static_cast<uint32_t>(std::clamp(
                scissorHeight, 0, framebufferHeight - scissor.offset.y))};
        vkCmdSetScissor(state.commandBuffer, 0, 1, &scissor);
    }
#endif
}

void CommandBuffer::resetScissor() {
    hasCustomScissor = false;

#ifdef OPENGL
    glDisable(GL_SCISSOR_TEST);
#endif
}

void CommandBuffer::bindDrawingState(
    std::shared_ptr<DrawingState> drawingState) {
    boundDrawingState = std::move(drawingState);
}

void CommandBuffer::unbindDrawingState() { boundDrawingState = nullptr; }

auto CommandBuffer::draw(uint vertexCount, uint instanceCount, uint firstVertex,
                         [[maybe_unused]] uint firstInstance, int objectId)
    -> void {
#ifdef OPENGL
    if (boundDrawingState != nullptr) {
        boundDrawingState->bind();
    }
    glDrawArraysInstanced(GL_TRIANGLES, firstVertex, vertexCount,
                          instanceCount);
    if (boundDrawingState != nullptr) {
        boundDrawingState->unbind();
    }
#elif defined(METAL)
    if (boundPipeline == nullptr || framebuffer == nullptr) {
        return;
    }

    auto &state = metal::commandBufferState(this);
    ensureRenderEncoder(this, device, framebuffer, boundPipeline,
                        clearColorValue, clearDepthValue);
    if (state.encoder == nullptr) {
        return;
    }
    if (hasCustomScissor) {
        applyScissor();
    }

    if (boundDrawingState != nullptr &&
        boundDrawingState->vertexBuffer != nullptr) {
        auto &vertexState =
            metal::bufferState(boundDrawingState->vertexBuffer.get());
        if (vertexState.buffer != nullptr) {
            state.encoder->setVertexBuffer(vertexState.buffer, 0,
                                           kVertexStreamBufferIndex);
        }
    }

    if (boundDrawingState != nullptr &&
        boundDrawingState->instanceBuffer != nullptr) {
        auto &instanceState =
            metal::bufferState(boundDrawingState->instanceBuffer.get());
        if (instanceState.buffer != nullptr) {
            state.encoder->setVertexBuffer(instanceState.buffer, 0,
                                           kInstanceStreamBufferIndex);
        }
    } else {
        state.encoder->setVertexBytes(
            kIdentityInstanceMatrix,
            static_cast<NS::UInteger>(sizeof(kIdentityInstanceMatrix)),
            kInstanceStreamBufferIndex);
    }

    auto &pipelineState = metal::pipelineState(boundPipeline.get());
    state.encoder->drawPrimitives(pipelineState.primitiveType,
                                  static_cast<NS::UInteger>(firstVertex),
                                  static_cast<NS::UInteger>(vertexCount),
                                  static_cast<NS::UInteger>(instanceCount),
                                  static_cast<NS::UInteger>(firstInstance));
    state.hasDraw = true;
#elif VULKAN
    if (boundPipeline == nullptr || framebuffer == nullptr) {
        throw std::runtime_error(
            "Vulkan command buffer cannot draw without a bound pipeline and "
            "framebuffer");
    }

    auto &state = vulkan::commandBufferState(this);

    if (!state.recording) {
        throw std::runtime_error(
            "Vulkan command buffer is not recording before draw");
    }

    if (!state.rendering) {
        throw std::runtime_error(
            "Vulkan command buffer is not rendering before draw");
    }

    if (boundPipeline->shaderProgram == nullptr ||
        boundPipeline->shaderProgram->isComputeProgram()) {
        throw std::runtime_error(
            "Vulkan command buffer cannot draw with a compute shader program");
    }

    const auto target = vulkan::getRenderTargetSignature(framebuffer, device);
    const VkExtent2D targetExtent =
        vulkan::getRenderExtent(framebuffer, device);

    vulkan::bindPipeline(this, boundPipeline.get(), target, targetExtent);
    if (hasCustomScissor) {
        applyScissor();
    }

    vulkan::bindVulkanDrawingState(this, boundDrawingState, boundPipeline);

    vkCmdDraw(state.commandBuffer, vertexCount, instanceCount, firstVertex,
              firstInstance);
#endif

    detail::emit(DrawEvent{std::to_string(objectId), DrawType::Draw,
                           static_cast<unsigned int>(device->frameCount)});
    drawCallCount++;
}

void CommandBuffer::drawIndexed(uint indexCount, uint instanceCount,
                                uint firstIndex,
                                [[maybe_unused]] int vertexOffset,
                                [[maybe_unused]] uint firstInstance,
                                int objectId) {
#ifdef OPENGL
    if (boundDrawingState != nullptr) {
        boundDrawingState->bind();
    }
    glDrawElementsInstanced(GL_TRIANGLES, indexCount, GL_UNSIGNED_INT,
                            (void *)(uintptr_t)(firstIndex * sizeof(uint)),
                            instanceCount);
    if (boundDrawingState != nullptr) {
        boundDrawingState->unbind();
    }
#elif defined(METAL)
    if (boundPipeline == nullptr || framebuffer == nullptr) {
        return;
    }
    if (boundDrawingState == nullptr ||
        boundDrawingState->indexBuffer == nullptr) {
        return;
    }

    auto &state = metal::commandBufferState(this);
    ensureRenderEncoder(this, device, framebuffer, boundPipeline,
                        clearColorValue, clearDepthValue);
    if (state.encoder == nullptr) {
        return;
    }
    if (hasCustomScissor) {
        applyScissor();
    }

    if (boundDrawingState->vertexBuffer != nullptr) {
        auto &vertexState =
            metal::bufferState(boundDrawingState->vertexBuffer.get());
        if (vertexState.buffer != nullptr) {
            state.encoder->setVertexBuffer(vertexState.buffer, 0,
                                           kVertexStreamBufferIndex);
        }
    }

    if (boundDrawingState->instanceBuffer != nullptr) {
        auto &instanceState =
            metal::bufferState(boundDrawingState->instanceBuffer.get());
        if (instanceState.buffer != nullptr) {
            state.encoder->setVertexBuffer(instanceState.buffer, 0,
                                           kInstanceStreamBufferIndex);
        }
    } else {
        state.encoder->setVertexBytes(
            kIdentityInstanceMatrix,
            static_cast<NS::UInteger>(sizeof(kIdentityInstanceMatrix)),
            kInstanceStreamBufferIndex);
    }

    auto &indexState = metal::bufferState(boundDrawingState->indexBuffer.get());
    if (indexState.buffer == nullptr) {
        return;
    }

    auto &pipelineState = metal::pipelineState(boundPipeline.get());
    state.encoder->drawIndexedPrimitives(
        pipelineState.primitiveType, static_cast<NS::UInteger>(indexCount),
        MTL::IndexTypeUInt32, indexState.buffer,
        static_cast<NS::UInteger>(firstIndex * sizeof(uint)),
        static_cast<NS::UInteger>(instanceCount), vertexOffset,
        static_cast<NS::UInteger>(firstInstance));
    state.hasDraw = true;
#elif defined(VULKAN)
    const IndexedDrawRange range{firstIndex, indexCount};
    drawVulkanIndexedRanges({&range, 1}, instanceCount, vertexOffset,
                            firstInstance, objectId);
#endif

#ifndef VULKAN
    detail::emit(DrawEvent{std::to_string(objectId), DrawType::Indexed,
                           static_cast<unsigned int>(device->frameCount)});
    drawCallCount++;
#endif
}

void CommandBuffer::drawIndexedRanges(std::span<const IndexedDrawRange> ranges,
                                      int objectId) {
#ifdef VULKAN
    if (!ranges.empty()) {
        drawVulkanIndexedRanges(ranges, 1, 0, 0, objectId);
    }
#else
    for (const auto &range : ranges) {
        drawIndexed(range.indexCount, 1, range.firstIndex, 0, 0, objectId);
    }
#endif
}

#ifdef VULKAN
void CommandBuffer::drawVulkanIndexedRanges(
    std::span<const IndexedDrawRange> ranges, uint instanceCount,
    int vertexOffset, uint firstInstance, int objectId) {
    if (boundPipeline == nullptr) {
        throw std::runtime_error("Vulkan indexed draw requires a pipeline");
    }

    if (framebuffer == nullptr) {
        throw std::runtime_error("Vulkan indexed draw requires an active pass");
    }

    if (boundDrawingState == nullptr ||
        boundDrawingState->indexBuffer == nullptr) {
        throw std::runtime_error(
            "Vulkan indexed draw requires an index buffer");
    }

    auto &state = vulkan::commandBufferState(this);
    if (!state.recording || !state.rendering) {
        throw std::runtime_error(
            "Vulkan indexed draw requires active rendering");
    }

    const auto target = vulkan::getRenderTargetSignature(framebuffer, device);
    const VkExtent2D extent = vulkan::getRenderExtent(framebuffer, device);

    vulkan::bindPipeline(this, boundPipeline.get(), target, extent);
    if (hasCustomScissor) {
        applyScissor();
    }

    vulkan::bindVulkanDrawingState(this, boundDrawingState, boundPipeline);

    auto &index = vulkan::bufferState(boundDrawingState->indexBuffer.get());
    if (index.buffer == VK_NULL_HANDLE) {
        throw std::runtime_error("Vulkan index buffer is not initialized");
    }

    vkCmdBindIndexBuffer(state.commandBuffer, index.buffer, 0,
                         VK_INDEX_TYPE_UINT32);

    for (const auto &range : ranges) {
        vkCmdDrawIndexed(state.commandBuffer, range.indexCount, instanceCount,
                         range.firstIndex, vertexOffset, firstInstance);
        detail::emit(DrawEvent{std::to_string(objectId), DrawType::Indexed,
                               static_cast<unsigned int>(device->frameCount)});
    }
    drawCallCount += static_cast<int>(ranges.size());
}
#endif

void CommandBuffer::drawPatches(uint vertexCount, uint firstVertex,
                                int objectId) {
#ifdef OPENGL
    if (boundDrawingState != nullptr) {
        boundDrawingState->bind();
    }
    if (boundPipeline != nullptr) {
        glPatchParameteri(GL_PATCH_VERTICES, boundPipeline->getPatchVertices());
    }
    glDrawArrays(GL_PATCHES, firstVertex, vertexCount);
    if (boundDrawingState != nullptr) {
        boundDrawingState->unbind();
    }
#elif defined(METAL)
    if (boundPipeline == nullptr || framebuffer == nullptr) {
        return;
    }
    auto &state = metal::commandBufferState(this);
    ensureRenderEncoder(this, device, framebuffer, boundPipeline,
                        clearColorValue, clearDepthValue);
    if (state.encoder == nullptr) {
        return;
    }
    if (hasCustomScissor) {
        applyScissor();
    }

    if (boundDrawingState != nullptr &&
        boundDrawingState->vertexBuffer != nullptr) {
        auto &vertexState =
            metal::bufferState(boundDrawingState->vertexBuffer.get());
        if (vertexState.buffer != nullptr) {
            state.encoder->setVertexBuffer(vertexState.buffer, 0,
                                           kVertexStreamBufferIndex);
        }
    }
    if (boundDrawingState == nullptr ||
        boundDrawingState->instanceBuffer == nullptr) {
        state.encoder->setVertexBytes(
            kIdentityInstanceMatrix,
            static_cast<NS::UInteger>(sizeof(kIdentityInstanceMatrix)),
            kInstanceStreamBufferIndex);
    } else {
        auto &instanceState =
            metal::bufferState(boundDrawingState->instanceBuffer.get());
        if (instanceState.buffer != nullptr) {
            state.encoder->setVertexBuffer(instanceState.buffer, 0,
                                           kInstanceStreamBufferIndex);
        }
    }
    auto &pipelineState = metal::pipelineState(boundPipeline.get());
    state.encoder->drawPrimitives(pipelineState.primitiveType,
                                  static_cast<NS::UInteger>(firstVertex),
                                  static_cast<NS::UInteger>(vertexCount));
    state.hasDraw = true;
#elif defined(VULKAN)
    if (boundPipeline == nullptr || framebuffer == nullptr) {
        throw std::runtime_error(
            "Vulkan patch draw requires pipeline and framebuffer");
    }

    auto &state = vulkan::commandBufferState(this);
    if (!state.rendering) {
        throw std::runtime_error("Vulkan patch draw requires active rendering");
    }

    auto &pipelineState = vulkan::pipelineState(boundPipeline.get());
    if (!pipelineState.hasTessellation) {
        throw std::runtime_error(
            "drawPatches requires a tessellation pipeline");
    }

    const auto target = vulkan::getRenderTargetSignature(framebuffer, device);
    const auto extent = vulkan::getRenderExtent(framebuffer, device);

    vulkan::bindPipeline(this, boundPipeline.get(), target, extent);
    if (hasCustomScissor) {
        applyScissor();
    }
    vulkan::bindVulkanDrawingState(this, boundDrawingState, boundPipeline);

    vkCmdDraw(state.commandBuffer, vertexCount, 1, firstVertex, 0);
#endif

    detail::emit(DrawEvent{std::to_string(objectId), DrawType::Patch,
                           static_cast<unsigned int>(device->frameCount)});
    drawCallCount++;
}

void CommandBuffer::dispatch(uint threadCountX, uint threadCountY,
                             uint threadCountZ) {
#ifdef OPENGL
    (void)threadCountX;
    (void)threadCountY;
    (void)threadCountZ;
    throw std::runtime_error("Compute dispatch is not supported on OpenGL");
#elif defined(METAL)
    if (boundPipeline == nullptr || boundPipeline->shaderProgram == nullptr) {
        return;
    }
    if (!boundPipeline->shaderProgram->isComputeProgram()) {
        throw std::runtime_error("Dispatch requires a compute shader program");
    }
    if (device == nullptr) {
        throw std::runtime_error("Metal command buffer has no device");
    }

    auto &deviceState = metal::deviceState(device);
    if (deviceState.device == nullptr || deviceState.queue == nullptr) {
        throw std::runtime_error("Metal device queue is not initialized");
    }

    auto &state = metal::commandBufferState(this);
    if (state.encoder != nullptr) {
        state.encoder->endEncoding();
        state.encoder = nullptr;
        state.textureBindingsInitialized = false;
    }
    if (state.commandBuffer == nullptr) {
        state.commandBuffer = deviceState.queue->commandBuffer();
    }
    if (state.computeEncoder == nullptr) {
        state.computeEncoder = state.commandBuffer->computeCommandEncoder();
        if (state.computeEncoder == nullptr) {
            throw std::runtime_error(
                "Failed to create Metal compute command encoder");
        }
    }

    MTL::ComputePipelineState *computeState =
        getComputePipelineState(device, boundPipeline);
    if (computeState == nullptr) {
        throw std::runtime_error(
            "Metal compute pipeline state creation failed");
    }
    state.computeEncoder->setComputePipelineState(computeState);
    uploadComputeUniformBuffers(boundPipeline, state.computeEncoder,
                                deviceState.device);
    bindComputeTextures(boundPipeline, state.computeEncoder,
                        deviceState.device);
    auto &pipelineState = metal::pipelineState(boundPipeline.get());
    for (const auto &[binding, accelerationStructure] :
         pipelineState.primitiveAccelerationStructures) {
        if (accelerationStructure == nullptr ||
            accelerationStructure->blas == nullptr ||
            !accelerationStructure->isBuilt) {
            throw std::runtime_error(
                "Metal primitive acceleration structure is unavailable");
        }
        state.computeEncoder->setAccelerationStructure(
            accelerationStructure->blas, binding);
    }
    for (const auto &[binding, accelerationStructure] :
         pipelineState.instanceAccelerationStructures) {
        if (accelerationStructure == nullptr ||
            accelerationStructure->tlas == nullptr ||
            !accelerationStructure->isBuilt) {
            throw std::runtime_error(
                "Metal instance acceleration structure is unavailable");
        }
        state.computeEncoder->setAccelerationStructure(
            accelerationStructure->tlas, binding);
    }

    NS::UInteger tgX =
        static_cast<NS::UInteger>(boundPipeline->getComputeThreadgroupSizeX());
    NS::UInteger tgY =
        static_cast<NS::UInteger>(boundPipeline->getComputeThreadgroupSizeY());
    NS::UInteger tgZ =
        static_cast<NS::UInteger>(boundPipeline->getComputeThreadgroupSizeZ());
    tgX = std::max<NS::UInteger>(1, tgX);
    tgY = std::max<NS::UInteger>(1, tgY);
    tgZ = std::max<NS::UInteger>(1, tgZ);

    NS::UInteger maxThreads = std::max<NS::UInteger>(
        1, computeState->maxTotalThreadsPerThreadgroup());
    while (tgX * tgY * tgZ > maxThreads) {
        if (tgZ > 1) {
            tgZ = std::max<NS::UInteger>(1, tgZ / 2);
            continue;
        }
        if (tgY > 1) {
            tgY = std::max<NS::UInteger>(1, tgY / 2);
            continue;
        }
        if (tgX > 1) {
            tgX = std::max<NS::UInteger>(1, tgX / 2);
            continue;
        }
        break;
    }

    NS::UInteger countX = std::max<NS::UInteger>(1, threadCountX);
    NS::UInteger countY = std::max<NS::UInteger>(1, threadCountY);
    NS::UInteger countZ = std::max<NS::UInteger>(1, threadCountZ);
    MTL::Size threadsPerGroup = MTL::Size(tgX, tgY, tgZ);
    MTL::Size threadgroups =
        MTL::Size((countX + tgX - 1) / tgX, (countY + tgY - 1) / tgY,
                  (countZ + tgZ - 1) / tgZ);
    state.computeEncoder->dispatchThreadgroups(threadgroups, threadsPerGroup);
    state.hasDraw = true;
#elif defined(VULKAN)
    if (boundPipeline == nullptr || boundPipeline->shaderProgram == nullptr) {
        throw std::runtime_error("Vulkan dispatch requires a bound pipeline");
    }

    if (!boundPipeline->shaderProgram->isComputeProgram()) {
        throw std::runtime_error("Vulkan dispatch requires a compute pipeline");
    }

    auto &state = vulkan::commandBufferState(this);

    if (!state.recording) {
        throw std::runtime_error(
            "Vulkan dispatch requires command buffer recording");
    }

    if (state.rendering) {
        endPass();
    }

    vulkan::RenderTargetSignature dummyTarget{};

    vulkan::bindPipeline(this, boundPipeline.get(), dummyTarget, {1, 1});

    const uint32_t groupSizeX =
        std::max<uint32_t>(1, boundPipeline->getComputeThreadgroupSizeX());

    const uint32_t groupSizeY =
        std::max<uint32_t>(1, boundPipeline->getComputeThreadgroupSizeY());

    const uint32_t groupSizeZ =
        std::max<uint32_t>(1, boundPipeline->getComputeThreadgroupSizeZ());

    const uint32_t groupsX =
        (std::max(threadCountX, 1u) + groupSizeX - 1) / groupSizeX;

    const uint32_t groupsY =
        (std::max(threadCountY, 1u) + groupSizeY - 1) / groupSizeY;

    const uint32_t groupsZ =
        (std::max(threadCountZ, 1u) + groupSizeZ - 1) / groupSizeZ;

    vkCmdDispatch(state.commandBuffer, groupsX, groupsY, groupsZ);
#endif
}

void CommandBuffer::dispatchRays(uint width, uint height, uint depth) {
#ifdef VULKAN
    if (boundPipeline == nullptr || boundPipeline->shaderProgram == nullptr ||
        !boundPipeline->shaderProgram->isRayTracingProgram()) {
        throw std::runtime_error(
            "dispatchRays requires a ray-tracing pipeline");
    }
    auto &state = vulkan::commandBufferState(this);
    if (!state.recording) {
        throw std::runtime_error(
            "dispatchRays requires command buffer recording");
    }
    if (state.rendering) {
        endPass();
    }
    vulkan::RenderTargetSignature target{};
    vulkan::bindPipeline(this, boundPipeline.get(), target, {1, 1});
    auto &pipelineState = vulkan::pipelineState(boundPipeline.get());
    if (pipelineState.rayTracingPipeline == VK_NULL_HANDLE ||
        pipelineState.shaderBindingTable == nullptr) {
        throw std::runtime_error(
            "Ray-tracing pipeline has no shader-binding table");
    }
    auto &device = vulkan::deviceState(Device::globalInstance);
    if (device.traceRays == nullptr) {
        throw std::runtime_error(
            "Vulkan ray-tracing commands are unavailable");
    }
    state.retain(pipelineState.shaderBindingTable);
    device.traceRays(state.commandBuffer, &pipelineState.raygenRegion,
                     &pipelineState.missRegion, &pipelineState.hitRegion,
                     &pipelineState.callableRegion, std::max(width, 1u),
                     std::max(height, 1u), std::max(depth, 1u));
#else
    (void)width;
    (void)height;
    (void)depth;
    throw std::runtime_error("Ray tracing is not supported by this backend");
#endif
}

void CommandBuffer::computeBarrier() {
#ifdef METAL
    auto &state = metal::commandBufferState(this);
    if (state.computeEncoder != nullptr) {
        state.computeEncoder->memoryBarrier(MTL::BarrierScope(
            MTL::BarrierScopeBuffers | MTL::BarrierScopeTextures));
    }
#elif defined(VULKAN)

    auto &state = vulkan::commandBufferState(this);

    if (!state.recording) {
        throw std::runtime_error(
            "computeBarrier called outside Vulkan recording");
    }

    VkMemoryBarrier2 barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    barrier.srcAccessMask =
        VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                            VK_ACCESS_2_SHADER_READ_BIT;

    VkDependencyInfo dependency{};
    dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;

    vkCmdPipelineBarrier2(state.commandBuffer, &dependency);
#endif
}

void CommandBuffer::generateMipmaps(const std::shared_ptr<Texture> &texture) {
    if (texture == nullptr) {
        return;
    }
#ifdef OPENGL
    texture->generateMipmaps(0);
#elif defined(METAL)
    auto &state = metal::commandBufferState(this);
    auto &textureState = metal::textureState(texture.get());
    if (state.commandBuffer == nullptr || textureState.texture == nullptr ||
        textureState.texture->mipmapLevelCount() <= 1) {
        return;
    }
    if (state.encoder != nullptr) {
        state.encoder->endEncoding();
        state.encoder = nullptr;
    }
    if (state.computeEncoder != nullptr) {
        state.computeEncoder->endEncoding();
        state.computeEncoder = nullptr;
    }
    auto *blitEncoder = state.commandBuffer->blitCommandEncoder();
    blitEncoder->generateMipmaps(textureState.texture);
    blitEncoder->endEncoding();
#elif defined(VULKAN)
    auto &cmd = vulkan::commandBufferState(this);
    cmd.retain(texture);
    auto &tex = vulkan::textureState(texture.get());

    if (tex.mipLevels <= 1) {
        return;
    }

    if (!cmd.recording) {
        throw std::runtime_error("generateMipmaps requires command recording");
    }

    int32_t mipWidth = static_cast<int32_t>(tex.width);
    int32_t mipHeight = static_cast<int32_t>(tex.height);
    int32_t mipDepth = static_cast<int32_t>(tex.depth);

    VkFormatProperties properties{};
    auto &deviceState = vulkan::deviceState(device);
    vkGetPhysicalDeviceFormatProperties(deviceState.physicalDeviceInfo.device,
                                        tex.format, &properties);
    if (tex.sampleCount != VK_SAMPLE_COUNT_1_BIT ||
        (tex.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) == 0 ||
        (properties.optimalTilingFeatures &
         VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) == 0) {
        throw std::runtime_error(
            "Vulkan texture does not support mipmap generation");
    }

    for (uint32_t i = 1; i < tex.mipLevels; ++i) {
        VkImageMemoryBarrier2 toDestination{};
        toDestination.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        toDestination.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        toDestination.srcAccessMask =
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        toDestination.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        toDestination.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        toDestination.oldLayout = tex.layout;
        toDestination.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toDestination.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDestination.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDestination.image = tex.image;
        toDestination.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        toDestination.subresourceRange.baseMipLevel = i;
        toDestination.subresourceRange.levelCount = 1;
        toDestination.subresourceRange.baseArrayLayer = 0;
        toDestination.subresourceRange.layerCount = tex.arrayLayers;

        VkImageMemoryBarrier2 toSource{};
        toSource.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        toSource.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        toSource.srcAccessMask =
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        toSource.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        toSource.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        toSource.oldLayout = tex.layout;
        toSource.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toSource.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSource.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSource.image = tex.image;
        toSource.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        toSource.subresourceRange.baseMipLevel = i - 1;
        toSource.subresourceRange.levelCount = 1;
        toSource.subresourceRange.baseArrayLayer = 0;
        toSource.subresourceRange.layerCount = tex.arrayLayers;

        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        VkImageMemoryBarrier2 preparation[] = {toSource, toDestination};
        dep.imageMemoryBarrierCount = 2;
        dep.pImageMemoryBarriers = preparation;

        vkCmdPipelineBarrier2(cmd.commandBuffer, &dep);

        VkImageBlit blit{};
        blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.mipLevel = i - 1;
        blit.srcSubresource.baseArrayLayer = 0;
        blit.srcSubresource.layerCount = tex.arrayLayers;
        blit.srcOffsets[1] = {mipWidth, mipHeight, mipDepth};
        blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.dstSubresource.mipLevel = i;
        blit.dstSubresource.baseArrayLayer = 0;
        blit.dstSubresource.layerCount = tex.arrayLayers;

        const int32_t nextWidth = std::max(1, mipWidth / 2);

        const int32_t nextHeight = std::max(1, mipHeight / 2);

        const int32_t nextDepth = std::max(1, mipDepth / 2);
        blit.dstOffsets[1] = {nextWidth, nextHeight, nextDepth};

        vkCmdBlitImage(cmd.commandBuffer, tex.image,
                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tex.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                       VK_FILTER_LINEAR);

        VkImageMemoryBarrier2 restored[] = {toSource, toDestination};
        for (auto &barrier : restored) {
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            barrier.srcAccessMask =
                VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            barrier.dstAccessMask =
                VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            barrier.oldLayout = barrier.newLayout;
            barrier.newLayout = tex.layout;
        }
        dep.pImageMemoryBarriers = restored;
        vkCmdPipelineBarrier2(cmd.commandBuffer, &dep);

        mipWidth = nextWidth;
        mipHeight = nextHeight;
        mipDepth = nextDepth;
    }
#endif
}

bool CommandBuffer::performSpatialUpscale(
    const std::shared_ptr<Texture> &sourceTexture) {
#ifdef METAL
#ifdef __APPLE__
    return encodeMetalFXSpatialUpscale(this, device, sourceTexture);
#else
    (void)sourceTexture;
    return false;
#endif
#else
    (void)sourceTexture;
    return false;
#endif
}

void CommandBuffer::clearColor(float r, float g, float b, float a) {
#ifdef OPENGL
    glClearColor(r, g, b, a);
    glClear(GL_COLOR_BUFFER_BIT);
#elif defined(METAL)
    auto &state = metal::commandBufferState(this);
    state.clearColorPending = true;
#endif
    this->clearColorValue[0] = r;
    this->clearColorValue[1] = g;
    this->clearColorValue[2] = b;
    this->clearColorValue[3] = a;

#ifdef METAL
    if (state.passDescriptor != nullptr && state.encoder == nullptr) {
        configureColorAttachmentForClear(state.passDescriptor, 8,
                                         clearColorValue, true);
    }
#elif defined(VULKAN)
    auto &state = vulkan::commandBufferState(this);

    if (state.rendering) {
        uint32_t colorCount = framebuffer->isDefaultFramebuffer ? 1u : 0u;
        if (!framebuffer->isDefaultFramebuffer &&
            !framebuffer->colorBufferDisabled) {
            for (const auto &attachment : framebuffer->attachments) {
                colorCount += attachment.type == Attachment::Type::Color &&
                                      attachment.texture != nullptr
                                  ? 1u
                                  : 0u;
            }
            if (framebuffer->getDrawBufferCount() >= 0) {
                colorCount = std::min(
                    colorCount,
                    static_cast<uint32_t>(framebuffer->getDrawBufferCount()));
            }
        }
        std::vector<VkClearAttachment> clearAttachments(colorCount);
        for (uint32_t index = 0; index < colorCount; ++index) {
            clearAttachments[index].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            clearAttachments[index].colorAttachment = index;
            clearAttachments[index].clearValue.color = {{r, g, b, a}};
        }

        VkClearRect clearRect{};
        clearRect.rect.offset = {0, 0};
        clearRect.rect.extent = {static_cast<uint32_t>(framebuffer->width),
                                 static_cast<uint32_t>(framebuffer->height)};
        clearRect.baseArrayLayer = 0;
        clearRect.layerCount = 1;

        if (!clearAttachments.empty()) {
            vkCmdClearAttachments(
                state.commandBuffer,
                static_cast<uint32_t>(clearAttachments.size()),
                clearAttachments.data(), 1, &clearRect);
        }
    } else {
        state.clearColorPending = true;
    }
#endif
}

void CommandBuffer::clearDepth(float depth) {
#ifdef OPENGL
    glClearDepth(depth);
    glClear(GL_DEPTH_BUFFER_BIT);
#elif defined(METAL)
    auto &state = metal::commandBufferState(this);
    state.clearDepthPending = true;
#endif
    this->clearDepthValue = depth;

#ifdef METAL
    if (state.passDescriptor != nullptr && state.encoder == nullptr) {
        configureDepthAttachmentForClear(state.passDescriptor, clearDepthValue,
                                         true);
    }
#elif defined(VULKAN)
    auto &state = vulkan::commandBufferState(this);

    if (state.rendering) {
        bool hasDepth = framebuffer->isDefaultFramebuffer;
        if (!hasDepth) {
            for (const auto &attachment : framebuffer->attachments) {
                hasDepth =
                    (attachment.type == Attachment::Type::Depth ||
                     attachment.type == Attachment::Type::DepthStencil) &&
                    attachment.texture != nullptr;
                if (hasDepth) {
                    break;
                }
            }
        }
        if (!hasDepth) {
            return;
        }
        VkClearAttachment clearAttachment{};
        clearAttachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        clearAttachment.colorAttachment = 0;
        clearAttachment.clearValue.depthStencil.depth = depth;
        clearAttachment.clearValue.depthStencil.stencil = 0;

        VkClearRect clearRect{};
        clearRect.rect.offset = {0, 0};
        clearRect.rect.extent = {static_cast<uint32_t>(framebuffer->width),
                                 static_cast<uint32_t>(framebuffer->height)};
        clearRect.baseArrayLayer = 0;
        clearRect.layerCount = 1;

        vkCmdClearAttachments(state.commandBuffer, 1, &clearAttachment, 1,
                              &clearRect);
    } else {
        state.clearDepthPending = true;
    }
#endif
}

void CommandBuffer::clear(float r, float g, float b, float a, float depth) {
#ifdef OPENGL
    glClearColor(r, g, b, a);
    glClearDepth(depth);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
#elif defined(METAL)
    auto &state = metal::commandBufferState(this);
    state.clearColorPending = true;
    state.clearDepthPending = true;
#endif
    this->clearColorValue[0] = r;
    this->clearColorValue[1] = g;
    this->clearColorValue[2] = b;
    this->clearColorValue[3] = a;
    this->clearDepthValue = depth;

#ifdef METAL
    if (state.passDescriptor != nullptr && state.encoder == nullptr) {
        configureColorAttachmentForClear(state.passDescriptor, 8,
                                         clearColorValue, true);
        configureDepthAttachmentForClear(state.passDescriptor, clearDepthValue,
                                         true);
    }
#elif defined(VULKAN)
    auto &state = vulkan::commandBufferState(this);

    if (state.rendering) {
        uint32_t colorCount = framebuffer->isDefaultFramebuffer ? 1u : 0u;
        bool hasDepth = framebuffer->isDefaultFramebuffer;
        if (!framebuffer->isDefaultFramebuffer) {
            for (const auto &attachment : framebuffer->attachments) {
                if (attachment.type == Attachment::Type::Color &&
                    attachment.texture != nullptr &&
                    !framebuffer->colorBufferDisabled) {
                    colorCount++;
                }
                if ((attachment.type == Attachment::Type::Depth ||
                     attachment.type == Attachment::Type::DepthStencil) &&
                    attachment.texture != nullptr) {
                    hasDepth = true;
                }
            }
            if (framebuffer->getDrawBufferCount() >= 0) {
                colorCount = std::min(
                    colorCount,
                    static_cast<uint32_t>(framebuffer->getDrawBufferCount()));
            }
        }
        std::vector<VkClearAttachment> clearAttachments;
        clearAttachments.reserve(colorCount + (hasDepth ? 1u : 0u));
        for (uint32_t index = 0; index < colorCount; ++index) {
            VkClearAttachment color{};
            color.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            color.colorAttachment = index;
            color.clearValue.color = {{r, g, b, a}};
            clearAttachments.push_back(color);
        }
        if (hasDepth) {
            VkClearAttachment depthAttachment{};
            depthAttachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            depthAttachment.clearValue.depthStencil.depth = depth;
            clearAttachments.push_back(depthAttachment);
        }

        VkClearRect clearRect{};
        clearRect.rect.offset = {0, 0};
        clearRect.rect.extent = {static_cast<uint32_t>(framebuffer->width),
                                 static_cast<uint32_t>(framebuffer->height)};
        clearRect.baseArrayLayer = 0;
        clearRect.layerCount = 1;
        if (!clearAttachments.empty()) {
            vkCmdClearAttachments(
                state.commandBuffer,
                static_cast<uint32_t>(clearAttachments.size()),
                clearAttachments.data(), 1, &clearRect);
        }
    } else {
        state.clearColorPending = true;
        state.clearDepthPending = true;
    }
#endif
}

#ifdef METAL
void CommandBuffer::bindPrimitiveAccelerationStructure(
    const std::shared_ptr<PrimitiveAccelerationStructure> &as,
    uint32_t binding) {
    if (boundPipeline == nullptr) {
        throw std::runtime_error(
            "Cannot bind an acceleration structure without a pipeline");
    }
    auto &pipelineState = metal::pipelineState(boundPipeline.get());
    pipelineState.instanceAccelerationStructures.erase(binding);
    pipelineState.primitiveAccelerationStructures[binding] = as;
}

void CommandBuffer::bindInstanceAccelerationStructure(
    const std::shared_ptr<InstanceAccelerationStructure> &as,
    uint32_t binding) {
    if (boundPipeline == nullptr) {
        throw std::runtime_error(
            "Cannot bind an acceleration structure without a pipeline");
    }
    auto &pipelineState = metal::pipelineState(boundPipeline.get());
    pipelineState.primitiveAccelerationStructures.erase(binding);
    pipelineState.instanceAccelerationStructures[binding] = as;
}
#endif

} // namespace opal
