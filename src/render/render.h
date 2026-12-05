#pragma once

#include "utils.h"

struct Triangle;
struct AABB;
struct BVHNode;

class Render
{
public:
	Render(const RenderContextDeps& rcd, const SwapchainDeps& scd, const CommandDeps& cd, const SyncDeps& syd);
	void initialize();
	void cleanup();
	DrawFrameResult drawFrame();
	void cleanupForRecreate();
	void recreate();

private:
	void createStorageImage();
	void createCameraUBO();
	void createTriangleBuffer();
	void createSceneInfoUBO();

	void createBVH();
	void createBVHBuffer();


	void createDescriptorSetLayout();
	void createDescriptorPool();
	void createDescriptorSets();

	void createComputePipeline();

private:
	void updateCameraUBO();

private: // auxiliary
	std::vector<Triangle> loadModel(const std::string& path);

	AABB computeTriangleAABB(const Triangle& triangle);
	AABB mergeAABB(const AABB& a, const AABB& b);
	float surfaceArea(const AABB& box);
	int buildBVH(int start, int end);


private:
	const VkPhysicalDevice& physicalDevice;
	const VkDevice& device;
	const VkQueue& graphicsQueue;
	const VkQueue& presentQueue;

	const VkSwapchainKHR& swapChain;
	const VkExtent2D& swapChainExtent;
	const VkFormat& swapChainImageFormat;
	const std::vector<VkImage>& swapChainImages;

	const std::vector<VkCommandBuffer>& commandBuffers;

	const std::vector<VkSemaphore>& imageAvailableSemaphores;
	const std::vector<VkSemaphore>& renderFinishedSemaphores;
	const std::vector<VkFence>& inFlightFences;


private:
	uint32_t currentFrame = 0;
	uint32_t frameCount = 0;

	std::vector<Triangle> triangles;

	std::vector<int> triangleIndices;
	std::vector<AABB> triangleAABBs;
	std::vector<glm::vec3> triangleCentroids;
	std::vector<BVHNode> bvhNodes;


	VkImage storageImage;
	VkDeviceMemory storageImageMemory;
	VkImageView storageImageView;

	VkBuffer cameraUBO;
	VkDeviceMemory cameraUBOMemory;
	void* cameraUBOMapped = nullptr;

	VkBuffer sceneInfoUBO;
	VkDeviceMemory sceneInfoUBOMemory;

	VkBuffer triangleBuffer;
	VkDeviceMemory triangleBufferMemory;

	VkBuffer triIndicesBuffer;
	VkDeviceMemory triIndicesBufferMemory;
	VkBuffer bvhBuffer;
	VkDeviceMemory bvhBufferMemory;


	VkDescriptorSetLayout descriptorSetLayout;
	VkDescriptorPool descriptorPool;
	std::vector<VkDescriptorSet> descriptorSets;

	VkPipelineLayout pipelineLayout;
	VkPipeline pipeline;
};


struct CameraUBO
{
	glm::vec4 camPos;
	glm::vec4 camForward;
	glm::vec4 camRight;
	glm::vec4 camUp;
	glm::vec4 params;
};

struct Triangle
{
	glm::vec4 v[3];
};

struct SceneInfo
{
	alignas(16) uint32_t triangleCount;
};

struct AABB
{
	glm::vec3 min;
	glm::vec3 max;
};

struct alignas(16) BVHNode
{
	glm::vec3 boundsMin;
	int leftChild;
	glm::vec3 boundsMax;
	int rightChild;
	int triCount;
};
static_assert(sizeof(BVHNode) == 48, "BVHNode alignment is wrong!");