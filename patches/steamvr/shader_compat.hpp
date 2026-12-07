#pragma once
// Guarded compatibility path for a vertex shader that reads its output layer
// from a uniform buffer the pipeline layout does not provide. No vendor shader
// files are changed. Other shaders and valid layouts pass through.
//
// Recognized structurally, not by version: a vertex shader that stores to the
// BuiltIn Layer output a 32-bit integer loaded through one access chain into a
// Uniform Block variable at set 0, binding 0, which nothing else references.
// The variant writes layer 0 instead and no longer declares that variable, so
// it uses nothing the layout lacks. Pipelines whose layout does provide that
// vertex uniform keep the original module.
static bool diagnosticUnlitVariant(const VkShaderModuleCreateInfo *ci,
                                   std::vector<uint32_t> &words) {
  enum : uint32_t { Source = 3, Name = 5, MemberName = 6, String = 7, Line = 8,
                    EntryPoint = 15, TypeInt = 21, TypePointer = 32, Constant = 43,
                    Function = 54, Variable = 59, Load = 61, Store = 62,
                    AccessChain = 65, Decorate = 71, MemberDecorate = 72,
                    CopyObject = 83 };
  if (ci->codeSize % 4 || ci->codeSize < 20 || ci->pCode[0] != 0x07230203)
    return false;
  const uint32_t *code = ci->pCode;
  const size_t size = ci->codeSize / 4, bound = code[3];
  // Real modules number their IDs densely; this also bounds the tables below.
  if (bound > size)
    return false;
  std::vector<uint8_t> layer(bound), binding0(bound), set0(bound), block(bound),
      int32(bound);
  std::vector<uint32_t> pointee(bound), uniformType(bound);
  std::vector<size_t> loads(bound), chains(bound);
  size_t function = 0, store = 0;
  bool vertex = false;
  const auto id = [&](uint32_t value) { return value < bound; };
  for (size_t pos = 5; pos < size;) {
    const uint32_t count = code[pos] >> 16, op = code[pos] & 0xffff;
    if (!count || pos + count > size)
      return false;
    const uint32_t *w = code + pos;
    if (op == EntryPoint && count > 1 && w[1] == 0) // Vertex
      vertex = true;
    if (op == Decorate && count == 3 && id(w[1]))
      block[w[1]] |= w[2] == 2; // Block, not the storage-buffer BufferBlock
    if (op == Decorate && count == 4 && id(w[1])) {
      layer[w[1]] |= w[2] == 11 && w[3] == 9; // BuiltIn Layer
      binding0[w[1]] |= w[2] == 33 && w[3] == 0;
      set0[w[1]] |= w[2] == 34 && w[3] == 0;
    }
    if (op == TypeInt && count == 4 && id(w[1]))
      int32[w[1]] = w[2] == 32;
    if (op == TypePointer && count == 4 && id(w[1]) && id(w[3]))
      pointee[w[1]] = w[3];
    if (op == Variable && count >= 4 && id(w[2]) && w[3] == 2) // StorageClass Uniform
      uniformType[w[2]] = w[1];
    if (op == Load && count == 4 && id(w[2]))
      loads[w[2]] = pos;
    if (op == AccessChain && count >= 5 && id(w[2]))
      chains[w[2]] = pos;
    if (op == Store && count == 3 && id(w[1]) && layer[w[1]]) {
      if (store)
        return false;
      store = pos;
    }
    if (op == Function && !function)
      function = pos;
    pos += count;
  }
  if (!vertex || !store || !function || !id(code[store + 2]))
    return false;
  const size_t load = loads[code[store + 2]];
  if (!load || !id(code[load + 1]) || !int32[code[load + 1]] || !id(code[load + 3]))
    return false;
  const size_t chain = chains[code[load + 3]];
  if (!chain)
    return false;
  const uint32_t buffer = code[chain + 3];
  if (!id(buffer) || !binding0[buffer] || !set0[buffer] || !id(uniformType[buffer]) ||
      !block[pointee[uniformType[buffer]]])
    return false;
  // The buffer and the chain must have no other use. Literal words that
  // happen to equal an ID only make this stricter.
  size_t uses = 0;
  for (size_t pos = 5; pos < size; pos += code[pos] >> 16) {
    const uint32_t count = code[pos] >> 16, op = code[pos] & 0xffff;
    if (op == Source || op == Name || op == MemberName || op == String || op == Line ||
        op == EntryPoint || op == Decorate || op == MemberDecorate)
      continue;
    for (uint32_t i = 1; i < count; i++)
      uses += code[pos + i] == buffer || code[pos + i] == code[chain + 2];
  }
  if (uses != 4) // Each defined once, the buffer chained once, the chain loaded once.
    return false;

  // Copy the module with a new constant 0 before the first function, the
  // load replaced by a copy of it, and the buffer's variable, access chain,
  // name, decorations and entry-point interface entry left out.
  const uint32_t zero = uint32_t(bound);
  words.assign(code, code + 5);
  words[3] = zero + 1;
  for (size_t pos = 5; pos < size;) {
    const uint32_t *w = code + pos;
    const uint32_t count = w[0] >> 16, op = w[0] & 0xffff;
    pos += count;
    if (w == code + function)
      words.insert(words.end(), {(4u << 16) | Constant, code[load + 1], zero, 0});
    if (w == code + chain || (op == Variable && w[2] == buffer) ||
        ((op == Name || op == Decorate) && w[1] == buffer))
      continue;
    if (w == code + load) {
      words.insert(words.end(), {(4u << 16) | CopyObject, w[1], w[2], zero});
    } else if (op == EntryPoint) {
      // Model, function, then the name: words up to one holding its NUL byte.
      uint32_t interface = 3;
      while (interface < count && (w[interface] & 0xff) && (w[interface] & 0xff00) &&
             (w[interface] & 0xff0000) && (w[interface] & 0xff000000))
        ++interface;
      const size_t start = words.size();
      words.insert(words.end(), w, w + std::min(interface + 1, count));
      for (uint32_t i = interface + 1; i < count; i++)
        if (w[i] != buffer)
          words.push_back(w[i]);
      words[start] = uint32_t(words.size() - start) << 16 | EntryPoint;
    } else {
      words.insert(words.end(), w, w + count);
    }
  }
  return true;
}

struct DiagnosticShaderDevice {
  std::unordered_map<VkDescriptorSetLayout, bool> vertexUniform;
  std::unordered_map<VkPipelineLayout, bool> pipelineUniform;
  std::unordered_map<VkShaderModule, VkShaderModule> variants;
};
// Never destroyed: Vulkan calls can arrive while the process exits.
static std::mutex &diagnosticShaderMutex = *new std::mutex;
static auto &diagnosticShaderDevices =
    *new std::unordered_map<VkDevice, DiagnosticShaderDevice>;
static VKAPI_ATTR VkResult VKAPI_CALL diagnosticCreateSetLayout(
    VkDevice d, const VkDescriptorSetLayoutCreateInfo *ci,
    const VkAllocationCallbacks *a, VkDescriptorSetLayout *out) {
  auto s = dstate(d);
  auto fn = s->createSetLayout;
  auto result = fn(d, ci, a, out);
  if (result == VK_SUCCESS) {
    bool uniform = false;
    for (uint32_t i = 0; i < ci->bindingCount; i++) {
      const auto &b = ci->pBindings[i];
      if (b.binding != 0)
        continue;
      uniform = b.descriptorCount &&
                (b.stageFlags & VK_SHADER_STAGE_VERTEX_BIT) &&
                (b.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                 b.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC);
      break;
    }
    std::lock_guard<std::mutex> lock(diagnosticShaderMutex);
    diagnosticShaderDevices[d].vertexUniform[*out] = uniform;
  }
  return result;
}
static VKAPI_ATTR void VKAPI_CALL diagnosticDestroySetLayout(
    VkDevice d, VkDescriptorSetLayout layout, const VkAllocationCallbacks *a) {
  {
    std::lock_guard<std::mutex> lock(diagnosticShaderMutex);
    auto it = diagnosticShaderDevices.find(d);
    if (it != diagnosticShaderDevices.end())
      it->second.vertexUniform.erase(layout);
  }
  auto s = dstate(d);
  s->destroySetLayout(d, layout, a);
}
static VKAPI_ATTR VkResult VKAPI_CALL diagnosticCreatePipelineLayout(
    VkDevice d, const VkPipelineLayoutCreateInfo *ci,
    const VkAllocationCallbacks *a, VkPipelineLayout *out) {
  auto s = dstate(d);
  auto result = s->createPipelineLayout(d, ci, a, out);
  if (result == VK_SUCCESS) {
    std::lock_guard<std::mutex> lock(diagnosticShaderMutex);
    auto &state = diagnosticShaderDevices[d];
    if (!ci->setLayoutCount)
      state.pipelineUniform[*out] = false;
    else {
      auto it = state.vertexUniform.find(ci->pSetLayouts[0]);
      if (it != state.vertexUniform.end())
        state.pipelineUniform[*out] = it->second;
    }
  }
  return result;
}
static VKAPI_ATTR void VKAPI_CALL diagnosticDestroyPipelineLayout(
    VkDevice d, VkPipelineLayout layout, const VkAllocationCallbacks *a) {
  {
    std::lock_guard<std::mutex> lock(diagnosticShaderMutex);
    auto it = diagnosticShaderDevices.find(d);
    if (it != diagnosticShaderDevices.end())
      it->second.pipelineUniform.erase(layout);
  }
  auto s = dstate(d);
  s->destroyPipelineLayout(d, layout, a);
}
static VKAPI_ATTR VkResult VKAPI_CALL
diagnosticCreateShader(VkDevice d, const VkShaderModuleCreateInfo *ci,
                       const VkAllocationCallbacks *a, VkShaderModule *out) {
  auto s = dstate(d);
  auto fn = s->createShader;
  auto result = fn(d, ci, a, out);
  if (result != VK_SUCCESS)
    return result;
  // Without memory for the variant, the original module is used unchanged.
  try {
    std::vector<uint32_t> words;
    if (diagnosticUnlitVariant(ci, words)) {
      VkShaderModuleCreateInfo local = *ci;
      local.codeSize = words.size() * 4;
      local.pCode = words.data();
      VkShaderModule variant = VK_NULL_HANDLE;
      if (fn(d, &local, a, &variant) == VK_SUCCESS) {
        try {
          std::lock_guard<std::mutex> lock(diagnosticShaderMutex);
          diagnosticShaderDevices[d].variants[*out] = variant;
        } catch (const std::bad_alloc &) {
          s->destroyShader(d, variant, a);
        }
      }
    }
  } catch (const std::bad_alloc &) {
  }
  return result;
}
static VKAPI_ATTR void VKAPI_CALL diagnosticDestroyShader(
    VkDevice d, VkShaderModule shader, const VkAllocationCallbacks *a) {
  VkShaderModule variant = VK_NULL_HANDLE;
  {
    std::lock_guard<std::mutex> lock(diagnosticShaderMutex);
    auto state = diagnosticShaderDevices.find(d);
    if (state != diagnosticShaderDevices.end()) {
      auto &variants = state->second.variants;
      auto it = variants.find(shader);
      if (it != variants.end()) {
        variant = it->second;
        variants.erase(it);
      }
    }
  }
  auto s = dstate(d);
  auto fn = s->destroyShader;
  if (variant)
    fn(d, variant, a);
  fn(d, shader, a);
}
static VKAPI_ATTR VkResult VKAPI_CALL
diagnosticCreateGraphics(VkDevice d, VkPipelineCache cache, uint32_t count,
                         const VkGraphicsPipelineCreateInfo *ci,
                         const VkAllocationCallbacks *a, VkPipeline *out) {
  auto s = dstate(d);
  auto fn = s->createGraphics;
  std::vector<VkGraphicsPipelineCreateInfo> infos;
  std::vector<std::vector<VkPipelineShaderStageCreateInfo>> stages;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(diagnosticShaderMutex);
    auto &state = diagnosticShaderDevices[d];
    for (uint32_t i = 0; i < count; i++) {
      auto layout = state.pipelineUniform.find(ci[i].layout);
      if (layout == state.pipelineUniform.end() || layout->second)
        continue;
      for (uint32_t j = 0; j < ci[i].stageCount; j++) {
        const auto &stage = ci[i].pStages[j];
        if (stage.stage != VK_SHADER_STAGE_VERTEX_BIT)
          continue;
        auto variant = state.variants.find(stage.module);
        if (variant == state.variants.end())
          continue;
        if (infos.empty()) {
          infos.assign(ci, ci + count);
          stages.resize(count);
        }
        if (stages[i].empty())
          stages[i].assign(ci[i].pStages, ci[i].pStages + ci[i].stageCount);
        stages[i][j].module = variant->second;
        infos[i].pStages = stages[i].data();
        changed = true;
      }
    }
  }
  return fn(d, cache, count, changed ? infos.data() : ci, a, out);
}
static void diagnosticDeviceCleanup(VkDevice d) {
  std::lock_guard<std::mutex> lock(diagnosticShaderMutex);
  diagnosticShaderDevices.erase(d);
}
