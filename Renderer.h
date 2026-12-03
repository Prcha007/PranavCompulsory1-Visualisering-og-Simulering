#ifndef RENDERER_H
#define RENDERER_H

#include "Logger.h"

#include <QWindow>
#include <vulkan/vulkan_core.h>

#include <glm/glm.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

// Forward declarations
struct SwapChainSupportDetails;
struct QueueFamilyIndices;

// One vertex represents one terrain point.
struct PointVertex
{
    glm::vec3 position;
    glm::vec3 color;
    glm::vec3 normal{0.0f, 1.0f, 0.0f};


    static VkVertexInputBindingDescription
    getBindingDescription();

    static std::array<VkVertexInputAttributeDescription, 3>
    getAttributeDescriptions();
};

// A neighbour value of -1 represents a boundary edge.
struct TerrainTriangle
{
    uint32_t vertices[3]{};
    int32_t neighbours[3]{-1, -1, -1};
};

// Camera matrix sent to the vertex shader.
struct PushConstants
{
    glm::mat4 viewProjection{1.0f};
};

class Renderer : public QWindow
{
    Q_OBJECT

public:
    explicit Renderer(QWindow* parent = nullptr);
    ~Renderer();

    void initVulkan();

    void setMainWindow(class MainWindow* mainWindowIn);

protected:
    // Qt event handlers
    void exposeEvent(QExposeEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    bool event(QEvent* event) override;

    // Qt captures key presses
    void keyPressEvent(QKeyEvent* event) override;

private:
    class MainWindow* mMainWindow{nullptr};

    // Base Vulkan variables
    VkInstance instance;
    VkDebugUtilsMessengerEXT debugMessenger;
    VkSurfaceKHR surface;

    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device;

    VkQueue graphicsQueue;
    VkQueue presentQueue;

    VkSwapchainKHR swapChain;
    std::vector<VkImage> swapChainImages;
    VkFormat swapChainImageFormat;
    VkExtent2D swapChainExtent;
    std::vector<VkImageView> swapChainImageViews;
    std::vector<VkFramebuffer> swapChainFramebuffers;

    VkRenderPass renderPass;
    VkPipelineLayout pipelineLayout;
    VkPipeline graphicsPipeline;

    VkCommandPool commandPool;
    std::vector<VkCommandBuffer> commandBuffers;

    std::vector<VkSemaphore> imageAvailableSemaphores;
    std::vector<VkSemaphore> renderFinishedSemaphores;
    std::vector<VkFence> inFlightFences;
    uint32_t currentFrame = 0;

    bool framebufferResized = false;

    // Terrain geometry generated from the point cloud
    std::vector<PointVertex> pointVertices;
    std::vector<TerrainTriangle> terrainTriangles;
    std::vector<uint32_t> triangleIndices;

    VkBuffer pointVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory pointVertexBufferMemory = VK_NULL_HANDLE;
    VkBuffer triangleIndexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory triangleIndexBufferMemory = VK_NULL_HANDLE;

    //ball geometry
    std::vector<PointVertex> ballLocalVertices;
    std::vector<PointVertex> ballWorldVertices;
    std::vector<uint32_t> ballIndices;

    VkBuffer ballVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory ballVertexBufferMemory = VK_NULL_HANDLE;

    VkBuffer ballIndexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory ballIndexBufferMemory = VK_NULL_HANDLE;

    //ball simulationn
    glm::vec3 ballPosition{6.0f, 0.0f, 5.0f};
    glm::vec3 ballVelocity{0.0f};
    glm::vec3 ballAcceleration{0.0f};

    //here we havee user editable starting position in the XZ terrain plane
    glm::vec2 ballStartXZ{0.0f, 0.0f};
    bool ballStartPositionInitialized = false;
    float ballStartMoveStep = 0.5f;

    float ballRadius = 0.30f;
    int32_t ballTriangle = -1;

    //second ball used for ballto ball collision
    std::vector<PointVertex> secondBallWorldVertices;

    VkBuffer secondBallVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory secondBallVertexBufferMemory = VK_NULL_HANDLE;

    glm::vec3 secondBallPosition{0.0f};
    glm::vec3 secondBallVelocity{0.0f};
    glm::vec3 secondBallAcceleration{0.0f};

    float secondBallRadius = 0.30f;
    int32_t secondBallTriangle = -1;

    std::chrono::steady_clock::time_point previousFrameTime{};
    bool ballSimulationInitialized = false;

    //high friction area in terrain XZ plane
    glm::vec2 frictionAreaCenter{0.0f, 0.0f};

    float frictionAreaHalfWidth = 2.0f;
    float frictionAreaHalfDepth = 1.5f;
    bool frictionAreaInitialized = false;
    bool ballWasInsideFrictionArea = false;

    //static cube obstacle
    glm::vec3 obstaclePosition{0.0f};
    glm::vec3 obstacleHalfSize{0.45f, 0.65f, 0.45f};

    bool obstacleInitialized = false;
    bool ballWasTouchingObstacle = false;

    //visual trace of the ball's movement
    std::vector<PointVertex> ballTraceVertices;

    VkBuffer ballTraceVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory ballTraceVertexBufferMemory = VK_NULL_HANDLE;

    uint32_t maximumTracePoints = 400;

    glm::vec3 lastTracePosition{0.0f};
    bool tracePositionInitialized = false;

    //trace showing the path of the second ball
    std::vector<PointVertex> secondBallTraceVertices;

    VkBuffer secondBallTraceVertexBuffer =VK_NULL_HANDLE;
    VkDeviceMemory secondBallTraceVertexBufferMemory =VK_NULL_HANDLE;
    glm::vec3 lastSecondBallTracePosition{0.0f};

    bool secondBallTracePositionInitialized =false;


    //biquadratic spline surface
    std::vector<glm::vec3> splineControlPoints;

    std::vector<float> splineKnotVectorU;
    std::vector<float> splineKnotVectorV;
    std::vector<PointVertex> splineVertices;
    std::vector<uint32_t> splineIndices;

    VkBuffer splineVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory splineVertexBufferMemory = VK_NULL_HANDLE;

    VkBuffer splineIndexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory splineIndexBufferMemory = VK_NULL_HANDLE;

    //the spline uses a 3 x 3 control-point grid
    uint32_t splineControlPointCountU = 4;
    uint32_t splineControlPointCountV = 3;

    //biquadratic means degree 2 in both directions
    uint32_t splineDegree = 2;

    //number of sampled points used for visualization
    uint32_t splineSamplesU = 31;
    uint32_t splineSamplesV = 31;

    //we can press B to show or hide the pink B spline surface
    bool showSplineSurface = false;

    // Logger
    class Logger& mLogger;
    LineEnd endl;

    // Vulkan setup
    void createInstance();
    void setupDebugMessenger();
    void createSurface();
    void pickPhysicalDevice();
    void createLogicalDevice();
    void createSwapChain();
    void createImageViews();
    void createRenderPass();
    void createGraphicsPipeline();
    void createFramebuffers();
    void createCommandPool();
    void createCommandBuffers();
    void createSyncObjects();


    // Terrain and triangulation functions
    void loadPointCloud(const std::string& filename);
    void constructRegularTriangulation(uint32_t gridWidth, uint32_t gridDepth);
    void calculateTriangleNeighbours();
    void calculateTerrainVertexNormals();

    void initializeFrictionArea();
    bool isInsideFrictionArea(float x,float z) const;
    void createStaticObstacle();
    void resolveBallObstacleCollision();
    void createBallTraceBuffer();
    void updateBallTrace();
    void updateBallTraceBuffer();
    void clearBallTrace();
    void saveTriangulation(const std::string& filename);
    void createPointVertexBuffer();
    void createTriangleIndexBuffer();

    void createSecondBallTraceBuffer();
    void updateSecondBallTrace();
    void updateSecondBallTraceBuffer();
    void clearSecondBallTrace();

    //simulation surface
    void createSimulationSurface(uint32_t gridWidth,uint32_t gridDepth,float surfaceSize);

    //ball geometry and Vulkan buffers
    void createBallMesh(uint32_t latitudeSegments,uint32_t longitudeSegments);

    void createBallBuffers();
    void updateBallVertexBuffer();

    //newton law simulation
    void initializeBallSimulation();
    bool placeBallAtStartPosition();
    void updateBallSimulation(float deltaTime);

    void initializeSecondBallSimulation();
    void updateSecondBallSimulation(float deltaTime);
    void createSecondBallBuffer();
    void updateSecondBallVertexBuffer();
    void resolveBallToBallCollision();

    //for biquadratic spline surface
    void initializeSplineControlPoints();
    void initializeSplineKnotVectors();

    uint32_t findSplineKnotInterval(
        const std::vector<float>& knotVector,
        uint32_t degree,
        uint32_t controlPointCount,
        float parameter) const;

    std::array<float, 3> computeQuadraticSplineCoefficients(
        float parameter,
        uint32_t knotInterval,
        const std::vector<float>& knotVector) const;

    glm::vec3 evaluateSplineSurface(float u,float v) const;

    void createSplineSurface();
    void createSplineBuffers();

    bool findTriangleAtPosition(float x,float z,uint32_t& triangleIndex,glm::vec3& barycentricCoordinates) const;

    glm::vec3 calculateTriangleNormal(uint32_t triangleIndex) const;

    float calculateSurfaceHeight(uint32_t triangleIndex,
        const glm::vec3& barycentricCoordinates) const;

    void createBuffer(
        VkDeviceSize size,
        VkBufferUsageFlags usage,
        VkMemoryPropertyFlags properties,
        VkBuffer& buffer,
        VkDeviceMemory& bufferMemory);

    uint32_t findMemoryType(
        uint32_t typeFilter,
        VkMemoryPropertyFlags properties);

    void cleanupSwapChain();
    void recreateSwapChain();

    void drawFrame();

    void recordCommandBuffer(
        VkCommandBuffer commandBuffer,
        uint32_t imageIndex);

    VkShaderModule createShaderModule(
        const std::vector<char>& code);

    VkSurfaceFormatKHR chooseSwapSurfaceFormat(
        const std::vector<VkSurfaceFormatKHR>& availableFormats);

    VkPresentModeKHR chooseSwapPresentMode(
        const std::vector<VkPresentModeKHR>& availablePresentModes);

    VkExtent2D chooseSwapExtent(
        const VkSurfaceCapabilitiesKHR& capabilities);

    bool isDeviceSuitable(VkPhysicalDevice device);
    bool checkDeviceExtensionSupport(VkPhysicalDevice device);

    QueueFamilyIndices findQueueFamilies(
        VkPhysicalDevice device);

    SwapChainSupportDetails querySwapChainSupport(
        VkPhysicalDevice device);

    std::vector<const char*> getRequiredExtensions();
    bool checkValidationLayerSupport();

    static VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(
        VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
        VkDebugUtilsMessageTypeFlagsEXT messageType,
        const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData,
        void* pUserData);

    void populateDebugMessengerCreateInfo(
        VkDebugUtilsMessengerCreateInfoEXT& createInfo);

    void cleanup();
};

#endif // RENDERER_H