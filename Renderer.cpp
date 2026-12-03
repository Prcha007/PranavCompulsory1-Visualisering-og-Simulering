#include "Renderer.h"
#include "Utilities.h"

#define GLM_FORCE_RADIANS
#define GLM_FORCE_DEPTH_ZERO_TO_ONE
#define GLM_ENABLE_EXPERIMENTAL
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtx/hash.hpp>

#include <iostream>
#include <stdexcept>
#include <algorithm>
#include <vector>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <cstddef>
#include <fstream>
#include <limits>
#include "Logger.h"
#include "MainWindow.h"
#include "unordered_map"
#include <cmath>
#include <array>
#include <limits>
#include <QKeyEvent>

#ifdef _WIN32			// Windows specific includes
#define NOMINMAX		// Prevent Windows.h from defining min/max macros
#include <windows.h>	// For HWND and GetModuleHandle
#include <vulkan/vulkan_win32.h>

#elif defined(__APPLE__)
#include <vulkan/vulkan_macos.h>
#include <vulkan/vulkan_metal.h>
#include <objc/objc.h>
#endif

VkVertexInputBindingDescription PointVertex::getBindingDescription()
{
    VkVertexInputBindingDescription description{};
    description.binding = 0;
    description.stride = sizeof(PointVertex);
    description.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    return description;
}

std::array<VkVertexInputAttributeDescription, 3> PointVertex::getAttributeDescriptions()
{
    std::array<VkVertexInputAttributeDescription, 3> descriptions{};

    descriptions[0].binding = 0;
    descriptions[0].location = 0;
    descriptions[0].format = VK_FORMAT_R32G32B32_SFLOAT;
    descriptions[0].offset = offsetof(PointVertex, position);

    descriptions[1].binding = 0;
    descriptions[1].location = 1;
    descriptions[1].format = VK_FORMAT_R32G32B32_SFLOAT;
    descriptions[1].offset = offsetof(PointVertex, color);

    descriptions[2].binding = 0;
    descriptions[2].location = 2;
    descriptions[2].format = VK_FORMAT_R32G32B32_SFLOAT;
    descriptions[2].offset = offsetof(PointVertex, normal);

    return descriptions;
}

Renderer::Renderer(QWindow* parent) : QWindow(parent), mLogger(Logger::getInstance())
{
    setSurfaceType(QWindow::VulkanSurface);		// Seems to be important to get this to work

    //Setup is done in the initVulkan() function
    //size of this window has to be set before initVulkan() is called
    //this is done in the MainWindow() constructor
}

Renderer::~Renderer()
{
    LOG("VulkanRenderer Destructor");
    cleanup();
}

void Renderer::initVulkan()
{
    createInstance();
    setupDebugMessenger();
    createSurface();
    pickPhysicalDevice();
    createLogicalDevice();

    //this loads terrain converted from the Kartverket LAZ file
    loadPointCloud(PATH + "laz_text.txt");

    //constructs the triangular surface from the LAS-derived points
    constructRegularTriangulation(100, 75);
    calculateTriangleNeighbours();
    calculateTerrainVertexNormals();

    initializeFrictionArea();


    saveTriangulation(PATH + "las_terrain_triangulation.txt");
    createStaticObstacle();
    createPointVertexBuffer();
    createTriangleIndexBuffer();

    initializeSplineControlPoints(); //spline initialization
    initializeSplineKnotVectors();
    createSplineSurface();
    createSplineBuffers();
    createSwapChain();

    createBallMesh(12, 20);
    createBallBuffers();
    createSecondBallBuffer();
    createBallTraceBuffer();
    createSecondBallTraceBuffer();

    initializeBallSimulation();
    initializeSecondBallSimulation();

    createImageViews();
    createRenderPass();
    createGraphicsPipeline();
    createFramebuffers();
    createCommandPool();
    createCommandBuffers();
    createSyncObjects();
}

void Renderer::loadPointCloud(const std::string& filename)
{
    std::ifstream file(filename);
    if (!file.is_open())
        throw std::runtime_error("failed to open point-cloud file: " + filename);

    std::size_t declaredPointCount = 0;
    if (!(file >> declaredPointCount) || declaredPointCount == 0)
        throw std::runtime_error("invalid point count in point-cloud file");

    struct SourcePoint
    {
        double x;
        double y;
        double z;
    };

    std::vector<SourcePoint> sourcePoints;
    sourcePoints.reserve(declaredPointCount);

    double minX = std::numeric_limits<double>::max();
    double minY = std::numeric_limits<double>::max();
    double minZ = std::numeric_limits<double>::max();
    double maxX = std::numeric_limits<double>::lowest();
    double maxY = std::numeric_limits<double>::lowest();
    double maxZ = std::numeric_limits<double>::lowest();

    for (std::size_t i = 0; i < declaredPointCount; ++i)
    {
        SourcePoint point{};
        if (!(file >> point.x >> point.y >> point.z))
            throw std::runtime_error("point-cloud file ended before the declared point count");

        sourcePoints.push_back(point);
        minX = std::min(minX, point.x);
        minY = std::min(minY, point.y);
        minZ = std::min(minZ, point.z);
        maxX = std::max(maxX, point.x);
        maxY = std::max(maxY, point.y);
        maxZ = std::max(maxZ, point.z);
    }

    const double centerX = (minX + maxX) * 0.5;
    const double centerY = (minY + maxY) * 0.5;
    const double horizontalSize = std::max(maxX - minX, maxY - minY);
    const double scale = horizontalSize > 0.0 ? 20.0 / horizontalSize : 1.0;
    const double elevationRange = std::max(maxZ - minZ, 1.0);

    pointVertices.clear();
    pointVertices.reserve(sourcePoints.size());

    for (const SourcePoint& point : sourcePoints)
    {
        PointVertex vertex{};

        // Geographic X remains X. Geographic elevation Z becomes Vulkan Y.
        // Geographic Y becomes negative Vulkan Z because this renderer is Y-up.
        vertex.position = glm::vec3(
            static_cast<float>((point.x - centerX) * scale),
            static_cast<float>((point.z - minZ) * scale),
            static_cast<float>(-(point.y - centerY) * scale));

        const float height = static_cast<float>((point.z - minZ) / elevationRange);
        vertex.color = glm::vec3(
            0.10f + 0.80f * height,
            0.35f + 0.55f * height,
            0.95f - 0.70f * height);

        pointVertices.push_back(vertex);
    }

    LOGP("Loaded %u terrain points", static_cast<unsigned int>(pointVertices.size()));
}

void Renderer::createSimulationSurface(
    uint32_t gridWidth,
    uint32_t gridDepth,
    float surfaceSize)
{
    pointVertices.clear();
    terrainTriangles.clear();
    triangleIndices.clear();

    if (gridWidth < 2 || gridDepth < 2)
    {
        throw std::runtime_error("Simulation surface requires at least a 2 x 2 grid.");
    }

    const float halfSize = surfaceSize * 0.5f;

    //generates vertices for a smooth bowl shaped surface
    for (uint32_t row = 0; row < gridDepth; ++row)
    {
        const float v =static_cast<float>(row) /static_cast<float>(gridDepth - 1);
        const float z = -halfSize + v * surfaceSize;

        for (uint32_t column = 0; column < gridWidth; ++column)
        {
            const float u =static_cast<float>(column) /static_cast<float>(gridWidth - 1);

            const float x = -halfSize + u * surfaceSize;
            const float y =0.035f * (x * x + z * z);

            PointVertex vertex{};
            vertex.position = glm::vec3(x, y, z);

            //blue greenishh terrain colour
            vertex.color = glm::vec3(0.10f + 0.20f * u,0.55f + 0.25f * v,0.90f);
            pointVertices.push_back(vertex);
        }
    }

    //converts every grid cell into two triangles
    for (uint32_t row = 0; row < gridDepth - 1; ++row)
    {
        for (uint32_t column = 0;
             column < gridWidth - 1;++column)
        {
            const uint32_t topLeft =
                row * gridWidth + column;

            const uint32_t topRight =
                topLeft + 1;

            const uint32_t bottomLeft =
                (row + 1) * gridWidth + column;

            const uint32_t bottomRight =
                bottomLeft + 1;

            TerrainTriangle firstTriangle{};
            firstTriangle.vertices[0] = topLeft;
            firstTriangle.vertices[1] = bottomLeft;
            firstTriangle.vertices[2] = topRight;

            terrainTriangles.push_back(firstTriangle);

            triangleIndices.push_back(topLeft);
            triangleIndices.push_back(bottomLeft);
            triangleIndices.push_back(topRight);

            TerrainTriangle secondTriangle{};
            secondTriangle.vertices[0] = topRight;
            secondTriangle.vertices[1] = bottomLeft;
            secondTriangle.vertices[2] = bottomRight;

            terrainTriangles.push_back(secondTriangle);

            triangleIndices.push_back(topRight);
            triangleIndices.push_back(bottomLeft);
            triangleIndices.push_back(bottomRight);
        }
    }

    mLogger << "Simulation surface created: "
            << pointVertices.size()
            << " vertices and "
            << terrainTriangles.size()
            << " triangles."<< endl;
}

void Renderer::createBallMesh(
    uint32_t latitudeSegments,
    uint32_t longitudeSegments)
{
    ballLocalVertices.clear();
    ballWorldVertices.clear();
    ballIndices.clear();

    if (latitudeSegments < 3 || longitudeSegments < 3)
    {
        throw std::runtime_error("Ball requires at least 3 latitude and longitude segments.");
    }

    constexpr float pi = 3.14159265359f;

    for (uint32_t latitude = 0;
         latitude <= latitudeSegments;
         ++latitude)
    {
        const float theta =
            pi * static_cast<float>(latitude) /
            static_cast<float>(latitudeSegments);

        const float sinTheta = std::sin(theta);
        const float cosTheta = std::cos(theta);

        for (uint32_t longitude = 0;
             longitude <= longitudeSegments;
             ++longitude)
        {
            const float phi =2.0f * pi *
                static_cast<float>(longitude) /
                static_cast<float>(longitudeSegments);

            const float sinPhi = std::sin(phi);
            const float cosPhi = std::cos(phi);

            PointVertex vertex{};

            //these are local coordinates around the sphere centre
            vertex.position = glm::vec3(
                ballRadius * sinTheta * cosPhi,
                ballRadius * cosTheta,
                ballRadius * sinTheta * sinPhi);

            //sphere's normal points from its centre toward its surface
            vertex.normal = glm::normalize(vertex.position);

            //this is ball
            vertex.color = glm::vec3(1.0f, 0.15f, 0.05f);

            ballLocalVertices.push_back(vertex);
        }
    }

    const uint32_t rowLength = longitudeSegments + 1;

    for (uint32_t latitude = 0;
         latitude < latitudeSegments;
         ++latitude)
    {
        for (uint32_t longitude = 0;
             longitude < longitudeSegments;
             ++longitude)
        {
            const uint32_t first =latitude * rowLength + longitude;
            const uint32_t second =first + rowLength;

            //first triangle
            ballIndices.push_back(first);
            ballIndices.push_back(second);
            ballIndices.push_back(first + 1);

            //second triangle
            ballIndices.push_back(first + 1);
            ballIndices.push_back(second);
            ballIndices.push_back(second + 1);
        }
    }

    //initially make the world vertex collection the same size
    ballWorldVertices = ballLocalVertices;

    mLogger << "Ball created: "
            << ballLocalVertices.size()
            << " vertices and "
            << ballIndices.size() / 3
            << " triangles."
            << endl;
}

void Renderer::constructRegularTriangulation(uint32_t gridWidth,uint32_t gridDepth)
{
    if (gridWidth < 2 || gridDepth < 2)
        throw std::runtime_error("triangulation grid must be at least 2 by 2");

    if (pointVertices.empty())
        throw std::runtime_error("cannot triangulate an empty point cloud");

    // Keep a copy because pointVertices will become the grid geometry.
    const std::vector<PointVertex> sourcePoints = pointVertices;

    float minX = std::numeric_limits<float>::max();
    float minZ = std::numeric_limits<float>::max();
    float maxX = std::numeric_limits<float>::lowest();
    float maxZ = std::numeric_limits<float>::lowest();

    for (const PointVertex& point : sourcePoints)
    {
        minX = std::min(minX, point.position.x);
        minZ = std::min(minZ, point.position.z);
        maxX = std::max(maxX, point.position.x);
        maxZ = std::max(maxZ, point.position.z);
    }

    const float sizeX = maxX - minX;
    const float sizeZ = maxZ - minZ;

    if (sizeX <= 0.0f || sizeZ <= 0.0f)
        throw std::runtime_error("point cloud has an invalid horizontal size");

    struct GridCell
    {
        double heightSum = 0.0;
        uint32_t pointCount = 0;
    };

    const std::size_t cellCount =static_cast<std::size_t>(gridWidth) * gridDepth;

    std::vector<GridCell> cells(cellCount);

    // Place every point into one regular grid cell.
    for (const PointVertex& point : sourcePoints)
    {
        const float normalizedX =(point.position.x - minX) / sizeX;

        const float normalizedZ =(point.position.z - minZ) / sizeZ;

        uint32_t column = std::min(static_cast<uint32_t>(normalizedX * static_cast<float>(gridWidth)),gridWidth - 1);
        uint32_t row = std::min(static_cast<uint32_t>(normalizedZ * static_cast<float>(gridDepth)),gridDepth - 1);

        GridCell& cell =
            cells[static_cast<std::size_t>(row) * gridWidth + column];

        cell.heightSum += point.position.y;
        ++cell.pointCount;
    }

    const uint32_t invalidIndex =std::numeric_limits<uint32_t>::max();

    // Maps grid cells to indices in pointVertices.
    std::vector<uint32_t> gridVertexIndices(
        cellCount,
        invalidIndex);

    pointVertices.clear();
    terrainTriangles.clear();
    triangleIndices.clear();

    const float cellSizeX =
        sizeX / static_cast<float>(gridWidth);

    const float cellSizeZ =
        sizeZ / static_cast<float>(gridDepth);

    // Create one vertex at the average height of every occupied cell.
    for (uint32_t row = 0; row < gridDepth; ++row)
    {
        for (uint32_t column = 0; column < gridWidth; ++column)
        {
            const std::size_t cellIndex =
                static_cast<std::size_t>(row) * gridWidth + column;

            const GridCell& cell = cells[cellIndex];

            if (cell.pointCount == 0)
                continue;

            const float averageHeight =
                static_cast<float>(
                    cell.heightSum /
                    static_cast<double>(cell.pointCount));

            PointVertex vertex{};

            vertex.position = glm::vec3(
                minX + (static_cast<float>(column) + 0.5f) * cellSizeX,
                averageHeight,
                minZ + (static_cast<float>(row) + 0.5f) * cellSizeZ);

            // The input data is already normalized to approximately 20 units.
            const float height =
                glm::clamp(averageHeight / 20.0f, 0.0f, 1.0f);

            vertex.color = glm::vec3(
                0.10f + 0.80f * height,
                0.35f + 0.55f * height,
                0.95f - 0.70f * height);

            gridVertexIndices[cellIndex] =
                static_cast<uint32_t>(pointVertices.size());

            pointVertices.push_back(vertex);
        }
    }

    // Split every complete grid square into two triangles.
    for (uint32_t row = 0; row + 1 < gridDepth; ++row)
    {
        for (uint32_t column = 0;
             column + 1 < gridWidth;
             ++column)
        {
            const uint32_t topLeft =
                gridVertexIndices[
                    static_cast<std::size_t>(row) * gridWidth +
                    column];

            const uint32_t topRight =
                gridVertexIndices[
                    static_cast<std::size_t>(row) * gridWidth +
                    column + 1];

            const uint32_t bottomLeft =
                gridVertexIndices[
                    static_cast<std::size_t>(row + 1) * gridWidth +
                    column];

            const uint32_t bottomRight =
                gridVertexIndices[
                    static_cast<std::size_t>(row + 1) * gridWidth +
                    column + 1];

            // Do not create triangles over missing terrain cells.
            if (topLeft == invalidIndex ||
                topRight == invalidIndex ||
                bottomLeft == invalidIndex ||
                bottomRight == invalidIndex)
            {
                continue;
            }

            TerrainTriangle first{};
            first.vertices[0] = topLeft;
            first.vertices[1] = bottomLeft;
            first.vertices[2] = topRight;
            terrainTriangles.push_back(first);

            TerrainTriangle second{};
            second.vertices[0] = topRight;
            second.vertices[1] = bottomLeft;
            second.vertices[2] = bottomRight;
            terrainTriangles.push_back(second);
        }
    }

    // Create the flat index list required by Vulkan.
    triangleIndices.reserve(terrainTriangles.size() * 3);

    for (const TerrainTriangle& triangle : terrainTriangles)
    {
        triangleIndices.push_back(triangle.vertices[0]);
        triangleIndices.push_back(triangle.vertices[1]);
        triangleIndices.push_back(triangle.vertices[2]);
    }

    if (terrainTriangles.empty())
        throw std::runtime_error(
            "regular triangulation produced no triangles");

    LOGP(
        "Regular triangulation: %u vertices",
        static_cast<unsigned int>(pointVertices.size()));

    LOGP(
        "Regular triangulation: %u triangles",
        static_cast<unsigned int>(terrainTriangles.size()));
}

void Renderer::calculateTerrainVertexNormals()
{
    for (PointVertex& vertex : pointVertices)
    {
        vertex.normal = glm::vec3(0.0f);
    }

    //calculate one normal for every triangle and add it to each of the triangle's three vertices.
    for (const TerrainTriangle& triangle : terrainTriangles)
    {
        PointVertex& vertexA =
            pointVertices[triangle.vertices[0]];

        PointVertex& vertexB =
            pointVertices[triangle.vertices[1]];

        PointVertex& vertexC =
            pointVertices[triangle.vertices[2]];

        const glm::vec3 edgeAB =
            vertexB.position - vertexA.position;

        const glm::vec3 edgeAC =
            vertexC.position - vertexA.position;

        glm::vec3 triangleNormal =
            glm::cross(edgeAB, edgeAC);

        //make the terrain normal point upward.
        if (triangleNormal.y < 0.0f)
        {
            triangleNormal = -triangleNormal;
        }

        vertexA.normal += triangleNormal;
        vertexB.normal += triangleNormal;
        vertexC.normal += triangleNormal;
    }

    // Average the surrounding triangle directions by
    // normalizing the accumulated value.
    for (PointVertex& vertex : pointVertices)
    {
        const float normalLength =
            glm::length(vertex.normal);

        if (normalLength > 0.000001f)
        {
            vertex.normal =glm::normalize(vertex.normal);
        }
        else
        {
            vertex.normal =glm::vec3(0.0f, 1.0f, 0.0f);
        }
    }

    mLogger
        << "Calculated smooth normals for "
        << pointVertices.size()<< " terrain vertices."<< endl;
}

void Renderer::initializeFrictionArea()
{
    if (terrainTriangles.empty() || pointVertices.empty())
    {
        return;
    }

    //use the same terrain region used for the initial ball position.
    const uint32_t triangleIndex =
        static_cast<uint32_t>(
            terrainTriangles.size() / 4);

    const TerrainTriangle& triangle =
        terrainTriangles[triangleIndex];

    const glm::vec3& a =
        pointVertices[triangle.vertices[0]].position;

    const glm::vec3& b =
        pointVertices[triangle.vertices[1]].position;

    const glm::vec3& c =
        pointVertices[triangle.vertices[2]].position;

    const glm::vec3 initialBallCentre =
        (a + b + c) / 3.0f;

    //this places the friction region in front of the ball
    frictionAreaCenter = glm::vec2(
        initialBallCentre.x + 2.5f,
        initialBallCentre.z + 1.25f);

    frictionAreaInitialized = true;

    //marks the friction area orange
    for (PointVertex& vertex : pointVertices)
    {
        if (isInsideFrictionArea(
                vertex.position.x,
                vertex.position.z))
        {
            vertex.color =
                glm::vec3(1.0f, 0.35f, 0.05f);
        }
    }

    mLogger
        << "Friction area initialized."<< endl;
}

bool Renderer::isInsideFrictionArea(
    float x,
    float z) const
{
    if (!frictionAreaInitialized)
    {
        return false;
    }

    return
        x >= frictionAreaCenter.x - frictionAreaHalfWidth &&
        x <= frictionAreaCenter.x + frictionAreaHalfWidth &&
        z >= frictionAreaCenter.y - frictionAreaHalfDepth &&
        z <= frictionAreaCenter.y + frictionAreaHalfDepth;
}


void Renderer::createStaticObstacle()
{
    if (!frictionAreaInitialized)
    {
        return;
    }

    //put the obstacle in the ball's path,near the middle of the friction area
    const float obstacleX = frictionAreaCenter.x - 0.8f;
    const float obstacleZ = frictionAreaCenter.y - 0.4f;

    uint32_t terrainTriangle = 0;
    glm::vec3 barycentricCoordinates{0.0f};

    if (!findTriangleAtPosition(
            obstacleX,
            obstacleZ,
            terrainTriangle,
            barycentricCoordinates))
    {
        mLogger
            << "Could not place static obstacle on terrain."
            << endl;

        return;
    }

    const float terrainHeight =
        calculateSurfaceHeight(
            terrainTriangle,
            barycentricCoordinates);

    // Position refers to the centre of the cube
    obstaclePosition = glm::vec3(
        obstacleX,
        terrainHeight + obstacleHalfSize.y,
        obstacleZ);

    const float left =
        obstaclePosition.x - obstacleHalfSize.x;

    const float right =
        obstaclePosition.x + obstacleHalfSize.x;

    const float bottom =
        obstaclePosition.y - obstacleHalfSize.y;

    const float top =
        obstaclePosition.y + obstacleHalfSize.y;

    const float back =
        obstaclePosition.z - obstacleHalfSize.z;

    const float front =
        obstaclePosition.z + obstacleHalfSize.z;

    const glm::vec3 obstacleColor(
        0.80f,
        0.10f,
        0.15f);

    //this adds one cube face using four unique vertices.
    auto addFace =
        [&](const glm::vec3& p0,
            const glm::vec3& p1,
            const glm::vec3& p2,
            const glm::vec3& p3,
            const glm::vec3& normal)
    {
        const uint32_t firstVertex =static_cast<uint32_t>(pointVertices.size());

        PointVertex v0{};
        v0.position = p0;
        v0.color = obstacleColor;
        v0.normal = normal;

        PointVertex v1{};
        v1.position = p1;
        v1.color = obstacleColor;
        v1.normal = normal;

        PointVertex v2{};
        v2.position = p2;
        v2.color = obstacleColor;
        v2.normal = normal;

        PointVertex v3{};
        v3.position = p3;
        v3.color = obstacleColor;
        v3.normal = normal;

        pointVertices.push_back(v0);
        pointVertices.push_back(v1);
        pointVertices.push_back(v2);
        pointVertices.push_back(v3);

        triangleIndices.push_back(firstVertex + 0);
        triangleIndices.push_back(firstVertex + 1);
        triangleIndices.push_back(firstVertex + 2);

        triangleIndices.push_back(firstVertex + 2);
        triangleIndices.push_back(firstVertex + 3);
        triangleIndices.push_back(firstVertex + 0);
    };

    //front face
    addFace(
        glm::vec3(left, bottom, front),
        glm::vec3(right, bottom, front),
        glm::vec3(right, top, front),
        glm::vec3(left, top, front),
        glm::vec3(0.0f, 0.0f, 1.0f));

    // back face
    addFace(
        glm::vec3(right, bottom, back),
        glm::vec3(left, bottom, back),
        glm::vec3(left, top, back),
        glm::vec3(right, top, back),
        glm::vec3(0.0f, 0.0f, -1.0f));

    // left face
    addFace(
        glm::vec3(left, bottom, back),
        glm::vec3(left, bottom, front),
        glm::vec3(left, top, front),
        glm::vec3(left, top, back),
        glm::vec3(-1.0f, 0.0f, 0.0f));

    //right face
    addFace(
        glm::vec3(right, bottom, front),
        glm::vec3(right, bottom, back),
        glm::vec3(right, top, back),
        glm::vec3(right, top, front),
        glm::vec3(1.0f, 0.0f, 0.0f));

    //top face
    addFace(
        glm::vec3(left, top, front),
        glm::vec3(right, top, front),
        glm::vec3(right, top, back),
        glm::vec3(left, top, back),
        glm::vec3(0.0f, 1.0f, 0.0f));

    //bottom face
    addFace(
        glm::vec3(left, bottom, back),
        glm::vec3(right, bottom, back),
        glm::vec3(right, bottom, front),
        glm::vec3(left, bottom, front),
        glm::vec3(0.0f, -1.0f, 0.0f));

    obstacleInitialized = true;

    mLogger<< "Static obstacle created."<< endl;
}

void Renderer::resolveBallObstacleCollision()
{
    if (!obstacleInitialized)
    {
        return;
    }

    const glm::vec3 boxMinimum =obstaclePosition - obstacleHalfSize;
    const glm::vec3 boxMaximum =obstaclePosition + obstacleHalfSize;

    //this finds the closest point on the cube to the ball centre
    const glm::vec3 closestPoint(
        std::clamp(ballPosition.x,boxMinimum.x,boxMaximum.x),
        std::clamp(ballPosition.y,boxMinimum.y,boxMaximum.y),
        std::clamp(ballPosition.z,boxMinimum.z,boxMaximum.z));

    const glm::vec3 difference =
        ballPosition - closestPoint;

    const float distanceSquared =
        glm::dot(difference, difference);

    const float radiusSquared =
        ballRadius * ballRadius;

    const bool collision =
        distanceSquared < radiusSquared;

    if (!collision)
    {
        ballWasTouchingObstacle = false;
        return;
    }

    glm::vec3 collisionNormal{0.0f};

    const float distance =std::sqrt(distanceSquared);

    if (distance > 0.000001f)
    {
        collisionNormal =difference / distance;
    }
    else
    {
        //fallback if the centre enters the cube
        glm::vec3 horizontalVelocity(ballVelocity.x,0.0f,ballVelocity.z);

        const float speed =glm::length(horizontalVelocity);

        if (speed > 0.000001f)
        {
            collisionNormal =-horizontalVelocity / speed;
        }
        else
        {
            collisionNormal =glm::vec3(-1.0f, 0.0f, 0.0f);
        }
    }

    //this moves the ball outside the obstacl
    const float penetration =
        ballRadius - distance;

    ballPosition +=
        collisionNormal * penetration;

    //reflects velocityy only when moving into the obstacle
    const float velocityTowardObstacle =
        glm::dot(ballVelocity,collisionNormal);

    if (velocityTowardObstacle < 0.0f)
    {
        const float restitution = 0.85f;
        ballVelocity -=(1.0f + restitution) *velocityTowardObstacle *collisionNormal;
    }

    if (!ballWasTouchingObstacle)
    {
        mLogger<< "Ball collided with static obstacle."<< endl;
    }

    ballWasTouchingObstacle = true;
}

void Renderer::createBallTraceBuffer()
{
    //every trace marker is one triangle with three vertices
    const VkDeviceSize bufferSize =static_cast<VkDeviceSize>(maximumTracePoints * 3 *sizeof(PointVertex));

    createBuffer(
        bufferSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        ballTraceVertexBuffer,
        ballTraceVertexBufferMemory);

    mLogger<< "Ball trace buffer created."<< endl;
}

void Renderer::updateBallTrace()
{
    const float minimumDistance = 0.08f;

    if (tracePositionInitialized)
    {
        const float distance =
            glm::length(
                ballPosition -
                lastTracePosition);

        if (distance < minimumDistance)
        {
            return;
        }
    }

    //remove the oldest marker when the buffer is full
    if (ballTraceVertices.size() / 3 >=maximumTracePoints)
    {
        ballTraceVertices.erase(ballTraceVertices.begin(),ballTraceVertices.begin() + 3);
    }

    //put each marker slightly above the terrain
    const glm::vec3 traceCentre(ballPosition.x,ballPosition.y - ballRadius + 0.04f,ballPosition.z);

    const float markerSize = 0.11f;
    const glm::vec3 traceColor(1.0f,1.0f,0.05f);

    PointVertex vertex0{};
    vertex0.position =traceCentre +glm::vec3(-markerSize, 0.0f, -markerSize);

    vertex0.color = traceColor;
    vertex0.normal = glm::vec3(0.0f, 1.0f, 0.0f);

    PointVertex vertex1{};
    vertex1.position =
        traceCentre +
        glm::vec3(markerSize, 0.0f, -markerSize);

    vertex1.color = traceColor;
    vertex1.normal = glm::vec3(0.0f, 1.0f, 0.0f);

    PointVertex vertex2{};
    vertex2.position =traceCentre +glm::vec3(0.0f, 0.0f, markerSize);

    vertex2.color = traceColor;
    vertex2.normal = glm::vec3(0.0f, 1.0f, 0.0f);

    ballTraceVertices.push_back(vertex0);
    ballTraceVertices.push_back(vertex1);
    ballTraceVertices.push_back(vertex2);

    lastTracePosition = ballPosition;
    tracePositionInitialized = true;

    updateBallTraceBuffer();
}

void Renderer::clearBallTrace()
{
    ballTraceVertices.clear();
    tracePositionInitialized = false;
}
void Renderer::updateBallTraceBuffer()
{
    if (ballTraceVertices.empty())
    {
        return;
    }

    const VkDeviceSize dataSize =static_cast<VkDeviceSize>(ballTraceVertices.size() *sizeof(PointVertex));

    void* mappedMemory = nullptr;

    if (vkMapMemory(device, ballTraceVertexBufferMemory,0,dataSize, 0,&mappedMemory) != VK_SUCCESS)
    {
        throw std::runtime_error("Failed to map ball trace memory.");
    }

    std::memcpy(
        mappedMemory,
        ballTraceVertices.data(),static_cast<std::size_t>(dataSize));

    vkUnmapMemory(device,ballTraceVertexBufferMemory);
}

void Renderer::createSecondBallTraceBuffer()
{
    //every trace marker contains three vertices
    const VkDeviceSize bufferSize =static_cast<VkDeviceSize>(maximumTracePoints *3 *sizeof(PointVertex));

    createBuffer(
        bufferSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        secondBallTraceVertexBuffer,
        secondBallTraceVertexBufferMemory);

    mLogger<< "Second ball trace buffer created."<< endl;
}

void Renderer::updateSecondBallTrace()
{
    const float minimumDistance = 0.08f;

    if (secondBallTracePositionInitialized)
    {
        const float distance =
            glm::length(
                secondBallPosition -
                lastSecondBallTracePosition);

        if (distance < minimumDistance)
        {
            return;
        }
    }

    //this removes the oldest marker when the buffer is full
    if (secondBallTraceVertices.size() / 3 >=
        maximumTracePoints)
    {
        secondBallTraceVertices.erase(
            secondBallTraceVertices.begin(),
            secondBallTraceVertices.begin() + 3);
    }

    //place the trace slightly above the terrain
    const glm::vec3 traceCentre(
        secondBallPosition.x,
        secondBallPosition.y -
            secondBallRadius + 0.04f,
        secondBallPosition.z);

    const float markerSize = 0.11f;

    //cyan color distinguishes this trace from the yellow first trace
    const glm::vec3 traceColor(0.05f,1.0f,1.0f);

    PointVertex vertex0{};
    vertex0.position =traceCentre +glm::vec3(-markerSize, 0.0f,-markerSize);

    vertex0.color = traceColor;
    vertex0.normal =glm::vec3(0.0f, 1.0f, 0.0f);

    PointVertex vertex1{};
    vertex1.position =traceCentre +glm::vec3(markerSize,0.0f, -markerSize);

    vertex1.color = traceColor;
    vertex1.normal =glm::vec3(0.0f, 1.0f, 0.0f);

    PointVertex vertex2{};
    vertex2.position =traceCentre +glm::vec3(0.0f,0.0f,markerSize);
    vertex2.color = traceColor;
    vertex2.normal =glm::vec3(0.0f, 1.0f, 0.0f);

    secondBallTraceVertices.push_back(vertex0);
    secondBallTraceVertices.push_back(vertex1);
    secondBallTraceVertices.push_back(vertex2);

    lastSecondBallTracePosition = secondBallPosition;

    secondBallTracePositionInitialized = true;

    updateSecondBallTraceBuffer();
}

void Renderer::updateSecondBallTraceBuffer()
{
    if (secondBallTraceVertices.empty())
    {
        return;
    }

    const VkDeviceSize dataSize =
        static_cast<VkDeviceSize>(
            secondBallTraceVertices.size() *
            sizeof(PointVertex));

    void* mappedMemory = nullptr;

    if (vkMapMemory(device,secondBallTraceVertexBufferMemory,0,dataSize,0,&mappedMemory) != VK_SUCCESS)
    {
        throw std::runtime_error("Failed to map second ball trace memory.");
    }

    std::memcpy(mappedMemory,secondBallTraceVertices.data(),static_cast<std::size_t>(dataSize));

    vkUnmapMemory(device, secondBallTraceVertexBufferMemory);
}

void Renderer::clearSecondBallTrace()
{
    secondBallTraceVertices.clear();
    secondBallTracePositionInitialized =false;
}

void Renderer::calculateTriangleNeighbours()
{
    struct EdgeOwner
    {
        std::size_t triangleIndex;
        uint32_t edgeIndex;
    };

    std::unordered_map<uint64_t, EdgeOwner> edgeOwners;

    auto makeEdgeKey = [](uint32_t first, uint32_t second)
    {
        const uint32_t smaller = std::min(first, second);
        const uint32_t larger = std::max(first, second);

        return
            (static_cast<uint64_t>(smaller) << 32) |
            static_cast<uint64_t>(larger);
    };

    for (std::size_t triangleIndex = 0;
         triangleIndex < terrainTriangles.size();
         ++triangleIndex)
    {
        TerrainTriangle& triangle =
            terrainTriangles[triangleIndex];

        // Reset all neighbours to boundary values.
        triangle.neighbours[0] = -1;
        triangle.neighbours[1] = -1;
        triangle.neighbours[2] = -1;

        // Neighbour 0 is across the edge opposite vertex 0
        // Neighbour 1 is across the edge opposite vertex 1
        // Neighbour 2 is across the edge opposite vertex 2
        const uint32_t edgeVertices[3][2] =
            {
                {triangle.vertices[1], triangle.vertices[2]},
                {triangle.vertices[2], triangle.vertices[0]},
                {triangle.vertices[0], triangle.vertices[1]}
            };

        for (uint32_t edgeIndex = 0;
             edgeIndex < 3;
             ++edgeIndex)
        {
            const uint64_t edgeKey = makeEdgeKey(
                edgeVertices[edgeIndex][0],
                edgeVertices[edgeIndex][1]);

            const auto existingEdge =
                edgeOwners.find(edgeKey);

            if (existingEdge == edgeOwners.end())
            {
                edgeOwners.emplace(
                    edgeKey,
                    EdgeOwner{triangleIndex, edgeIndex});
            }
            else
            {
                const EdgeOwner owner = existingEdge->second;

                triangle.neighbours[edgeIndex] =
                    static_cast<int32_t>(owner.triangleIndex);

                terrainTriangles[owner.triangleIndex]
                    .neighbours[owner.edgeIndex] =
                    static_cast<int32_t>(triangleIndex);
            }
        }
    }

    LOG("Calculated triangle neighbours");
}

void Renderer::saveTriangulation(
    const std::string& filename)
{
    std::ofstream file(filename);

    if (!file.is_open())
        throw std::runtime_error(
            "failed to create triangulation file: " + filename);

    // triangle count
    // vertex0 vertex1 vertex2 neighbour0 neighbour1 neighbour2
    file << terrainTriangles.size() << '\n';

    for (const TerrainTriangle& triangle : terrainTriangles)
    {
        file
            << triangle.vertices[0] << ' '
            << triangle.vertices[1] << ' '
            << triangle.vertices[2] << ' '
            << triangle.neighbours[0] << ' '
            << triangle.neighbours[1] << ' '
            << triangle.neighbours[2] << '\n';
    }

    if (!file)
        throw std::runtime_error(
            "failed while writing triangulation file: " + filename);

    LOGP(
        "Saved %u triangles to triangulation.txt",
        static_cast<unsigned int>(terrainTriangles.size()));
}

void Renderer::createPointVertexBuffer()
{
    if (pointVertices.empty())
        throw std::runtime_error("cannot create an empty point-cloud vertex buffer");

    const VkDeviceSize bufferSize =
        sizeof(PointVertex) * static_cast<VkDeviceSize>(pointVertices.size());

    createBuffer(
        bufferSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        pointVertexBuffer,
        pointVertexBufferMemory);

    void* mappedMemory = nullptr;
    if (vkMapMemory(device, pointVertexBufferMemory, 0, bufferSize, 0, &mappedMemory) != VK_SUCCESS)
        throw std::runtime_error("failed to map point-cloud vertex-buffer memory");

    std::memcpy(mappedMemory, pointVertices.data(), static_cast<std::size_t>(bufferSize));
    vkUnmapMemory(device, pointVertexBufferMemory);
}

void Renderer::createTriangleIndexBuffer()
{
    if (triangleIndices.empty())
        throw std::runtime_error(
            "cannot create an empty triangle index buffer");

    const VkDeviceSize bufferSize =
        sizeof(uint32_t) *
        static_cast<VkDeviceSize>(triangleIndices.size());

    createBuffer(
        bufferSize,
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        triangleIndexBuffer,
        triangleIndexBufferMemory);

    void* mappedMemory = nullptr;

    if (vkMapMemory(
            device,
            triangleIndexBufferMemory,
            0,
            bufferSize,
            0,
            &mappedMemory) != VK_SUCCESS)
    {
        throw std::runtime_error(
            "failed to map triangle index-buffer memory");
    }

    std::memcpy(
        mappedMemory,
        triangleIndices.data(),
        static_cast<std::size_t>(bufferSize));

    vkUnmapMemory(
        device,
        triangleIndexBufferMemory);

    LOGP(
        "Created index buffer with %u indices",
        static_cast<unsigned int>(triangleIndices.size()));
}

void Renderer::createBallBuffers()
{
    if (ballLocalVertices.empty() || ballIndices.empty())
    {
        throw std::runtime_error("Cannot create ball buffers because ball geometry is empty.");
    }

    const VkDeviceSize vertexBufferSize =sizeof(PointVertex) * ballWorldVertices.size();

    createBuffer(
        vertexBufferSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        ballVertexBuffer,
        ballVertexBufferMemory);

    const VkDeviceSize indexBufferSize =
        sizeof(uint32_t) * ballIndices.size();

    createBuffer(
        indexBufferSize,
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        ballIndexBuffer,
        ballIndexBufferMemory);

    void* indexData = nullptr;

    if (vkMapMemory(device,ballIndexBufferMemory,0,indexBufferSize,0,&indexData) != VK_SUCCESS)
    {
        throw std::runtime_error("Failed to map ball index buffer memory.");
    }

    std::memcpy(indexData,ballIndices.data(),static_cast<std::size_t>(indexBufferSize));

    vkUnmapMemory(device, ballIndexBufferMemory);
    updateBallVertexBuffer();
}

void Renderer::updateBallVertexBuffer()
{
    if (ballVertexBufferMemory == VK_NULL_HANDLE)
    {
        return;
    }

    ballWorldVertices = ballLocalVertices;

    for (PointVertex& vertex : ballWorldVertices)
    {
        vertex.position += ballPosition;
    }

    const VkDeviceSize bufferSize =
        sizeof(PointVertex) * ballWorldVertices.size();

    void* vertexData = nullptr;

    if (vkMapMemory(device,ballVertexBufferMemory,0,
            bufferSize,0,&vertexData) != VK_SUCCESS)
    {
        throw std::runtime_error("Failed to map ball vertex buffer memory.");
    }

    std::memcpy(vertexData,ballWorldVertices.data(),static_cast<std::size_t>(bufferSize));

    vkUnmapMemory(device, ballVertexBufferMemory);
}

void Renderer::createSecondBallBuffer()
{
    if (ballLocalVertices.empty())
    {
        throw std::runtime_error(
            "Cannot create second ball buffer because ball geometry is empty.");
    }

    secondBallWorldVertices = ballLocalVertices;

    const VkDeviceSize vertexBufferSize =
        sizeof(PointVertex) * secondBallWorldVertices.size();

    createBuffer(
        vertexBufferSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        secondBallVertexBuffer,
        secondBallVertexBufferMemory);

    updateSecondBallVertexBuffer();
}

void Renderer::updateSecondBallVertexBuffer()
{
    if (secondBallVertexBufferMemory == VK_NULL_HANDLE)
    {
        return;
    }

    secondBallWorldVertices = ballLocalVertices;

    for (PointVertex& vertex : secondBallWorldVertices)
    {
        vertex.position += secondBallPosition;

        // Blue-green color distinguishes the second ball.
        vertex.color = glm::vec3(0.10f,0.75f,0.35f);
    }

    const VkDeviceSize bufferSize =sizeof(PointVertex) * secondBallWorldVertices.size();

    void* vertexData = nullptr;

    if (vkMapMemory(device,secondBallVertexBufferMemory,0,bufferSize,0,&vertexData) != VK_SUCCESS)
    {
        throw std::runtime_error("Failed to map second ball vertex buffer memory.");
    }

    std::memcpy(vertexData,secondBallWorldVertices.data(),static_cast<std::size_t>(bufferSize));

    vkUnmapMemory(device, secondBallVertexBufferMemory);
}

void Renderer::initializeBallSimulation()
{
    if (terrainTriangles.empty() || pointVertices.empty())
    {
        throw std::runtime_error(
            "Cannot initialize ball without terrain.");
    }

    // Select a valid LAS-terrain triangle only the first time.
    if (!ballStartPositionInitialized)
    {
        const uint32_t triangleIndex =
            static_cast<uint32_t>(
                terrainTriangles.size() / 4);

        const TerrainTriangle& triangle =
            terrainTriangles[triangleIndex];

        const glm::vec3& a =
            pointVertices[triangle.vertices[0]].position;

        const glm::vec3& b =
            pointVertices[triangle.vertices[1]].position;

        const glm::vec3& c =
            pointVertices[triangle.vertices[2]].position;

        const glm::vec3 centre = (a + b + c) / 3.0f;

        ballStartXZ = glm::vec2(centre.x, centre.z);
        ballStartPositionInitialized = true;
    }

    if (!placeBallAtStartPosition())
    {
        throw std::runtime_error(
            "The selected ball starting position is outside the terrain.");
    }
}
void Renderer::initializeSecondBallSimulation()
{

    if (terrainTriangles.empty() ||
        pointVertices.empty())
    {
        throw std::runtime_error(
            "Cannot initialize second ball without terrain.");
    }

    updateBallTrace();

    //horizontal direction in which the first ball is moving
    glm::vec3 movementDirection(ballVelocity.x,0.0f,ballVelocity.z);

    if (glm::length(movementDirection) < 0.0001f)
    {
        movementDirection =glm::vec3(1.0f, 0.0f, 0.0f);
    }

    movementDirection =glm::normalize(movementDirection);

    // Place the second ball ahead of the first ball.
    const glm::vec3 desiredPosition =ballPosition +movementDirection * 2.5f;

    uint32_t triangleIndex = 0;
    glm::vec3 barycentricCoordinates{0.0f};

    if (!findTriangleAtPosition(
            desiredPosition.x,
            desiredPosition.z,
            triangleIndex,
            barycentricCoordinates))
    {
        throw std::runtime_error("Could not place second ball on terrain.");
    }

    const float surfaceHeight =calculateSurfaceHeight(triangleIndex,barycentricCoordinates);

    secondBallPosition = glm::vec3(desiredPosition.x,surfaceHeight + secondBallRadius,desiredPosition.z);

    secondBallTriangle =static_cast<int32_t>(triangleIndex);

    //the second ball travels toward the first ball
    secondBallVelocity =-movementDirection * 0.8f;

    secondBallAcceleration =glm::vec3(0.0f);

    updateSecondBallVertexBuffer();

    mLogger<< "Second ball placed on LAS-derived terrain."<< endl;
}


bool Renderer::placeBallAtStartPosition()
{
    uint32_t triangleIndex = 0;
    glm::vec3 barycentricCoordinates{0.0f};

    //to find LAS terrain triangle underneath the chosen XZ position
    if (!findTriangleAtPosition(ballStartXZ.x,ballStartXZ.y,triangleIndex,barycentricCoordinates))
    {
        mLogger
            << "Selected ball position is outside the terrain."
            << endl;

        return false;
    }

    const float surfaceHeight =calculateSurfaceHeight(triangleIndex,barycentricCoordinates);
    ballPosition = glm::vec3(ballStartXZ.x,surfaceHeight + ballRadius,ballStartXZ.y);

    ballTriangle = static_cast<int32_t>(triangleIndex);

    // Give the ball an initial velocity after placement.
    ballVelocity = glm::vec3(0.8f, 0.0f, 0.4f);
    ballAcceleration = glm::vec3(0.0f);

    ballWasInsideFrictionArea =isInsideFrictionArea(ballPosition.x,ballPosition.z);

    ballWasTouchingObstacle = false;
    clearBallTrace();
    previousFrameTime = std::chrono::steady_clock::now();
    ballSimulationInitialized = true;

    updateBallVertexBuffer();

    mLogger
        << "Ball start position: X = "
        << ballStartXZ.x
        << ", Z = "
        << ballStartXZ.y
        << endl;

    return true;
}


bool Renderer::findTriangleAtPosition(
    float x,
    float z,
    uint32_t& triangleIndex,
    glm::vec3& barycentricCoordinates) const
{
    const float epsilon = -0.0001f;

    for (uint32_t i = 0;
         i < static_cast<uint32_t>(terrainTriangles.size());
         ++i)
    {
        const TerrainTriangle& triangle =terrainTriangles[i];
        const glm::vec3& a =pointVertices[triangle.vertices[0]].position;
        const glm::vec3& b =pointVertices[triangle.vertices[1]].position;
        const glm::vec3& c =pointVertices[triangle.vertices[2]].position;

        //barycentric coordinates are calculated in the XZ plane
        const float denominator =(b.z - c.z) * (a.x - c.x) +(c.x - b.x) * (a.z - c.z);

        if (std::abs(denominator) < 0.000001f)
        {
            continue;
        }

        const float weightA =
            ((b.z - c.z) * (x - c.x) +
             (c.x - b.x) * (z - c.z)) /
            denominator;

        const float weightB =
            ((c.z - a.z) * (x - c.x) +
             (a.x - c.x) * (z - c.z)) /
            denominator;

        const float weightC =
            1.0f - weightA - weightB;

        if (weightA >= epsilon &&
            weightB >= epsilon &&
            weightC >= epsilon)
        {
            triangleIndex = i;

            barycentricCoordinates = glm::vec3(weightA,weightB, weightC);
            return true;
        }
    }

    return false;
}

glm::vec3 Renderer::calculateTriangleNormal(
    uint32_t triangleIndex) const
{
    if (triangleIndex >= terrainTriangles.size())
    {
        return glm::vec3(0.0f, 1.0f, 0.0f);
    }

    const TerrainTriangle& triangle =terrainTriangles[triangleIndex];
    const glm::vec3& a = pointVertices[triangle.vertices[0]].position;
    const glm::vec3& b =pointVertices[triangle.vertices[1]].position;
    const glm::vec3& c =pointVertices[triangle.vertices[2]].position;

    glm::vec3 normal =glm::normalize(glm::cross(b - a, c - a));

    //makes sure the normal always points upwardd direction
    if (normal.y < 0.0f)
    {
        normal = -normal;
    }

    return normal;
}

float Renderer::calculateSurfaceHeight(
    uint32_t triangleIndex,
    const glm::vec3& barycentricCoordinates) const
{
    if (triangleIndex >= terrainTriangles.size())
    {
        return 0.0f;
    }

    const TerrainTriangle& triangle =terrainTriangles[triangleIndex];
    const float heightA =pointVertices[triangle.vertices[0]].position.y;
    const float heightB =pointVertices[triangle.vertices[1]].position.y;
    const float heightC =pointVertices[triangle.vertices[2]].position.y;

    return
        barycentricCoordinates.x * heightA +
        barycentricCoordinates.y * heightB +
        barycentricCoordinates.z * heightC;
}

void Renderer::updateBallSimulation(float deltaTime)
{
    if (!ballSimulationInitialized ||
        deltaTime <= 0.0f)
    {
        return;
    }

    uint32_t currentTriangle = 0;
    glm::vec3 currentBarycentricCoordinates{0.0f};

    if (!findTriangleAtPosition(
            ballPosition.x,
            ballPosition.z,
            currentTriangle,
            currentBarycentricCoordinates))
    {
        //this resets the ball if it somehow leaves the surface
        initializeBallSimulation();
        return;
    }

    ballTriangle =static_cast<int32_t>(currentTriangle);

    const glm::vec3 triangleNormal =calculateTriangleNormal(currentTriangle);

    // Acceleration produced by gravity
    const glm::vec3 gravity(0.0f,-9.81f,0.0f);

    //this removes the part of gravity pointing into the surface
    ballAcceleration = gravity -glm::dot(gravity, triangleNormal) *triangleNormal;

    // Newton's second law:F = m * a
    // Gravity force is m * g. Dividing by mass gives acceleration

    //semi implicit Euler integration.
    ballVelocity +=ballAcceleration * deltaTime;

    // Keep the velocity tangent to the triangle.
    ballVelocity -=
        glm::dot(ballVelocity, triangleNormal) *
        triangleNormal;



    const glm::vec3 previousValidPosition = ballPosition;

    // Check whether the ball is inside the orange friction area
    const bool insideFrictionArea =
        isInsideFrictionArea(ballPosition.x,ballPosition.z);

    // Normal terrain has low resistance.
    // The orange region has much stronger resistance.
    const float frictionCoefficient =
        insideFrictionArea ? 1.5f : 0.35f;

    const float damping =
        std::exp(-frictionCoefficient * deltaTime);

    ballVelocity *= damping;
    ballPosition += ballVelocity * deltaTime;

    // Print a message only when the ball enters or leaves
    if (insideFrictionArea &&
        !ballWasInsideFrictionArea)
    {
        mLogger
            << "Ball entered the high-friction area."<< endl;
    }
    else if (!insideFrictionArea &&
             ballWasInsideFrictionArea)
    {
        mLogger
            << "Ball left the high-friction area."<< endl;
    }

    ballWasInsideFrictionArea =
        insideFrictionArea;

    //finds the triangle at the new position
    uint32_t newTriangle = 0;
    glm::vec3 newBarycentricCoordinates{0.0f};

    if (!findTriangleAtPosition(
            ballPosition.x,
            ballPosition.z,
            newTriangle,
            newBarycentricCoordinates))
    {
        // The new position entered a gap or left the LAS terrain.
        // Return to the last valid position and reverse the horizontal
        // velocity instead of continuously resetting the simulation.
        ballPosition = previousValidPosition;

        ballVelocity.x *= -0.7f;
        ballVelocity.z *= -0.7f;

        updateBallVertexBuffer();
        return;
    }

    ballTriangle =static_cast<int32_t>(newTriangle);

    const float surfaceHeight =
        calculateSurfaceHeight(newTriangle,newBarycentricCoordinates);

    //this keeps the bottom ofsphere on surface
    ballPosition.y =surfaceHeight + ballRadius;

    resolveBallObstacleCollision();

    //this records the final position after terrain and obstacle collision

    updateBallVertexBuffer();
}

void Renderer::updateSecondBallSimulation(
    float deltaTime)
{
    if (!ballSimulationInitialized ||
        deltaTime <= 0.0f)
    {
        return;
    }

    uint32_t currentTriangle = 0;
    glm::vec3 currentBarycentricCoordinates{0.0f};

    if (!findTriangleAtPosition(
            secondBallPosition.x,
            secondBallPosition.z,
            currentTriangle,
            currentBarycentricCoordinates))
    {
        initializeSecondBallSimulation();
        return;
    }

    secondBallTriangle =
        static_cast<int32_t>(currentTriangle);

    const glm::vec3 triangleNormal =
        calculateTriangleNormal(currentTriangle);

    const glm::vec3 gravity(0.0f,-9.81f,0.0f);

    //this projects gravity onto the terrain surface.
    secondBallAcceleration =
        gravity -glm::dot(gravity, triangleNormal) *triangleNormal;

    //semi implicit euler integration
    secondBallVelocity +=
        secondBallAcceleration * deltaTime;

    //this keeps velocity tangent to current triangle
    secondBallVelocity -=
        glm::dot(
            secondBallVelocity,
            triangleNormal) *
        triangleNormal;

    const glm::vec3 previousValidPosition =secondBallPosition;
    const bool insideFrictionArea =isInsideFrictionArea(secondBallPosition.x,secondBallPosition.z);
    const float frictionCoefficient =insideFrictionArea ? 1.5f : 0.35f;
    const float damping =std::exp(-frictionCoefficient * deltaTime);

    secondBallVelocity *= damping;

    secondBallPosition +=secondBallVelocity * deltaTime;

    uint32_t newTriangle = 0;
    glm::vec3 newBarycentricCoordinates{0.0f};

    if (!findTriangleAtPosition(
            secondBallPosition.x,
            secondBallPosition.z,
            newTriangle,
            newBarycentricCoordinates))
    {
        secondBallPosition =previousValidPosition;

        secondBallVelocity.x *= -0.7f;
        secondBallVelocity.z *= -0.7f;

        updateSecondBallVertexBuffer();
        return;
    }

    secondBallTriangle =static_cast<int32_t>(newTriangle);

    const float surfaceHeight =calculateSurfaceHeight(newTriangle,newBarycentricCoordinates);
    secondBallPosition.y =surfaceHeight + secondBallRadius;
    updateSecondBallVertexBuffer();
}

void Renderer::resolveBallToBallCollision()
{
    glm::vec3 collisionVector =secondBallPosition - ballPosition;
    float distance = glm::length(collisionVector);
    const float minimumDistance =ballRadius + secondBallRadius;

    if (distance >= minimumDistance)
    {
        return;
    }

    glm::vec3 collisionNormal;

    if (distance > 0.0001f)
    {
        collisionNormal =
            collisionVector / distance;
    }
    else
    {
        //fallback when both centres are at the same position
        collisionNormal =
            glm::vec3(1.0f, 0.0f, 0.0f);

        distance = 0.0f;
    }

    //separates overlapping balls equally
    const float penetration =
        minimumDistance - distance;

    const glm::vec3 positionCorrection =
        collisionNormal *
        (penetration * 0.5f);

    ballPosition -= positionCorrection;
    secondBallPosition += positionCorrection;

    const glm::vec3 relativeVelocity =secondBallVelocity - ballVelocity;
    const float velocityAlongNormal =glm::dot(relativeVelocity,collisionNormal);

    if (velocityAlongNormal < 0.0f)
    {
        //both balls have equal mass
        // 0.9 gives a nearly elastic collision
        const float restitution = 0.9f;
        const float inverseMassBall1 = 1.0f;
        const float inverseMassBall2 = 1.0f;

        const float impulseMagnitude =
            -(1.0f + restitution) *
            velocityAlongNormal /
            (inverseMassBall1 + inverseMassBall2);

        const glm::vec3 impulse =impulseMagnitude *collisionNormal;

        ballVelocity -=inverseMassBall1 * impulse;
        secondBallVelocity +=inverseMassBall2 * impulse;

        mLogger<< "Collision between the two balls."<< endl;
    }

    updateBallVertexBuffer();
    updateSecondBallVertexBuffer();
}

void Renderer::createBuffer(
    VkDeviceSize size,
    VkBufferUsageFlags usage,
    VkMemoryPropertyFlags properties,
    VkBuffer& buffer,
    VkDeviceMemory& bufferMemory)
{
    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = size;
    bufferInfo.usage = usage;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (vkCreateBuffer(device, &bufferInfo, nullptr, &buffer) != VK_SUCCESS)
        throw std::runtime_error("failed to create point-cloud vertex buffer");

    VkMemoryRequirements memoryRequirements{};
    vkGetBufferMemoryRequirements(device, buffer, &memoryRequirements);

    VkMemoryAllocateInfo allocationInfo{};
    allocationInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocationInfo.allocationSize = memoryRequirements.size;
    allocationInfo.memoryTypeIndex = findMemoryType(
        memoryRequirements.memoryTypeBits,
        properties);

    if (vkAllocateMemory(device, &allocationInfo, nullptr, &bufferMemory) != VK_SUCCESS)
        throw std::runtime_error("failed to allocate point-cloud vertex-buffer memory");

    if (vkBindBufferMemory(device, buffer, bufferMemory, 0) != VK_SUCCESS)
        throw std::runtime_error("failed to bind point-cloud vertex-buffer memory");
}

uint32_t Renderer::findMemoryType(
    uint32_t typeFilter,
    VkMemoryPropertyFlags properties)
{
    VkPhysicalDeviceMemoryProperties memoryProperties{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memoryProperties);

    for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i)
    {
        const bool supported = (typeFilter & (1u << i)) != 0;
        const bool hasProperties =
            (memoryProperties.memoryTypes[i].propertyFlags & properties) == properties;

        if (supported && hasProperties)
            return i;
    }

    throw std::runtime_error("failed to find suitable Vulkan memory type");
}

void Renderer::cleanupSwapChain()
{
    for (auto framebuffer : swapChainFramebuffers)
    {
        vkDestroyFramebuffer(device, framebuffer, nullptr);
    }

    for (auto imageView : swapChainImageViews)
    {
        vkDestroyImageView(device, imageView, nullptr);
    }

    vkDestroySwapchainKHR(device, swapChain, nullptr);
}

void Renderer::cleanup()
{
    if (device != VK_NULL_HANDLE)
    {
        vkDeviceWaitIdle(device);
    }

    cleanupSwapChain();

    if (pointVertexBuffer != VK_NULL_HANDLE)
        vkDestroyBuffer(device, pointVertexBuffer, nullptr);

    if (pointVertexBufferMemory != VK_NULL_HANDLE)
        vkFreeMemory(device, pointVertexBufferMemory, nullptr);

    if (triangleIndexBuffer != VK_NULL_HANDLE)
        vkDestroyBuffer(device,triangleIndexBuffer,nullptr);

    if (triangleIndexBufferMemory != VK_NULL_HANDLE)
        vkFreeMemory(device,triangleIndexBufferMemory,nullptr);

    vkDestroyPipeline(device, graphicsPipeline, nullptr);
    vkDestroyPipelineLayout(device, pipelineLayout, nullptr);

    vkDestroyRenderPass(device, renderPass, nullptr);

    for (size_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++)
    {
        vkDestroySemaphore(device, renderFinishedSemaphores[i], nullptr);
        vkDestroySemaphore(device, imageAvailableSemaphores[i], nullptr);
        vkDestroyFence(device, inFlightFences[i], nullptr);
    }

    vkDestroyCommandPool(device, commandPool, nullptr);

    if (ballIndexBuffer != VK_NULL_HANDLE)
    {
        vkDestroyBuffer(device,ballIndexBuffer,nullptr);
        ballIndexBuffer = VK_NULL_HANDLE;
    }

    if (ballIndexBufferMemory != VK_NULL_HANDLE)
    {
        vkFreeMemory(device,ballIndexBufferMemory,nullptr);
        ballIndexBufferMemory = VK_NULL_HANDLE;
    }

    if (ballVertexBuffer != VK_NULL_HANDLE)
    {
        vkDestroyBuffer(device,ballVertexBuffer,nullptr);
        ballVertexBuffer = VK_NULL_HANDLE;
    }

    if (ballVertexBufferMemory != VK_NULL_HANDLE)
    {
        vkFreeMemory(device,ballVertexBufferMemory,nullptr);
        ballVertexBufferMemory = VK_NULL_HANDLE;
    }

    if (splineIndexBuffer != VK_NULL_HANDLE)
    {
        vkDestroyBuffer(device,splineIndexBuffer,nullptr);
        splineIndexBuffer = VK_NULL_HANDLE;
    }

    if (splineIndexBufferMemory != VK_NULL_HANDLE)
    {
        vkFreeMemory(device,splineIndexBufferMemory,nullptr);
        splineIndexBufferMemory = VK_NULL_HANDLE;
    }

    if (secondBallVertexBuffer != VK_NULL_HANDLE)
    {
        vkDestroyBuffer(device,secondBallVertexBuffer,nullptr);
        secondBallVertexBuffer =VK_NULL_HANDLE;
    }

    if (secondBallVertexBufferMemory != VK_NULL_HANDLE)
    {
        vkFreeMemory(device,secondBallVertexBufferMemory,nullptr);
        secondBallVertexBufferMemory =VK_NULL_HANDLE;
    }
    if (splineVertexBuffer != VK_NULL_HANDLE)
    {
        vkDestroyBuffer(device,splineVertexBuffer,nullptr);
        splineVertexBuffer = VK_NULL_HANDLE;
    }

    if (splineVertexBufferMemory != VK_NULL_HANDLE)
    {
        vkFreeMemory(device,splineVertexBufferMemory,nullptr);
        splineVertexBufferMemory = VK_NULL_HANDLE;
    }

    if (ballTraceVertexBuffer != VK_NULL_HANDLE)
    {
        vkDestroyBuffer(device,ballTraceVertexBuffer,nullptr);
        ballTraceVertexBuffer = VK_NULL_HANDLE;
    }

    if (ballTraceVertexBufferMemory != VK_NULL_HANDLE)
    {
        vkFreeMemory(device,ballTraceVertexBufferMemory,nullptr);
        ballTraceVertexBufferMemory = VK_NULL_HANDLE;
    }

    if (ballTraceVertexBuffer != VK_NULL_HANDLE)
    {
        vkDestroyBuffer(device,ballTraceVertexBuffer,nullptr);

        ballTraceVertexBuffer =VK_NULL_HANDLE;
    }

    if (ballTraceVertexBufferMemory != VK_NULL_HANDLE)
    {
        vkFreeMemory(device,ballTraceVertexBufferMemory,nullptr);

        ballTraceVertexBufferMemory =VK_NULL_HANDLE;
    }

    //clean up the second ball's cyan trace buffer
    if (secondBallTraceVertexBuffer != VK_NULL_HANDLE)
    {
        vkDestroyBuffer(device,secondBallTraceVertexBuffer,nullptr);

        secondBallTraceVertexBuffer =VK_NULL_HANDLE;
    }

    if (secondBallTraceVertexBufferMemory != VK_NULL_HANDLE)
    {
        vkFreeMemory(device,secondBallTraceVertexBufferMemory,nullptr);

        secondBallTraceVertexBufferMemory =VK_NULL_HANDLE;
    }

    vkDestroyDevice(device, nullptr);
    vkDestroyDevice(device, nullptr);

    if (enableValidationLayers)
        DestroyDebugUtilsMessengerEXT(instance, debugMessenger, nullptr);

    vkDestroySurfaceKHR(instance, surface, nullptr);
    vkDestroyInstance(instance, nullptr);
}

void Renderer::recreateSwapChain() {
    int width = 0, height = 0;
    // glfwGetFramebufferSize(window, &width, &height);
    // while (width == 0 || height == 0) {
    // glfwGetFramebufferSize(window, &width, &height);
    // glfwWaitEvents();
    // }

    vkDeviceWaitIdle(device);

    cleanupSwapChain();

    createSwapChain();
    createImageViews();
    createFramebuffers();
}

void Renderer::createInstance()
{
#ifdef _WIN32
    if (enableValidationLayers && !checkValidationLayerSupport())
        throw std::runtime_error("validation layers requested, but not available!");

#elif defined(__APPLE__)    //Validation layers on Mac not working atm
    enableValidationLayers = false;
    LOG("Mac has no support for Validation layers atm.");
#endif

    //Information about the application itself
    //Mostly used for debugging
    //Needed in VkInstanceCreateInfo
    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "Hello Triangle";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "No Engine";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_0;

    VkInstanceCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &appInfo;

    // Not using GLFW, so need to do this another way
    std::vector<const char*> extensions = getRequiredExtensions();
    createInfo.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    createInfo.ppEnabledExtensionNames = extensions.data();

    VkDebugUtilsMessengerCreateInfoEXT debugCreateInfo{};
    if (enableValidationLayers)
    {
        createInfo.enabledLayerCount = static_cast<uint32_t>(validationLayers.size());
        createInfo.ppEnabledLayerNames = validationLayers.data();

        populateDebugMessengerCreateInfo(debugCreateInfo);
        createInfo.pNext = (VkDebugUtilsMessengerCreateInfoEXT*) &debugCreateInfo;
    } else {
        createInfo.enabledLayerCount = 0;
        createInfo.pNext = nullptr;
    }

    if (vkCreateInstance(&createInfo, nullptr, &instance) != VK_SUCCESS)
        throw std::runtime_error("failed to create instance!");
    else
        LOG("createInstance successful");
}

void Renderer::populateDebugMessengerCreateInfo(VkDebugUtilsMessengerCreateInfoEXT& createInfo)
{
    createInfo = {};
    createInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    createInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    createInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    createInfo.pfnUserCallback = debugCallback;
}

void Renderer::setupDebugMessenger()
{
    if (!enableValidationLayers)
        return;

    VkDebugUtilsMessengerCreateInfoEXT createInfo;
    populateDebugMessengerCreateInfo(createInfo);

    if (CreateDebugUtilsMessengerEXT(instance, &createInfo, nullptr, &debugMessenger) != VK_SUCCESS)
        throw std::runtime_error("failed to set up debug messenger!");
    else
        LOG("setupDebugMessenger successful");
}

void Renderer::createSurface()
{
    //Qt version, since we are not using GLFW:
#ifdef Q_OS_WIN
    VkWin32SurfaceCreateInfoKHR createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    createInfo.hwnd = reinterpret_cast<HWND>(this->winId());
    createInfo.hinstance = GetModuleHandle(nullptr);

    if (vkCreateWin32SurfaceKHR(instance, &createInfo, nullptr, &surface) != VK_SUCCESS)
        throw std::runtime_error("Failed to create a surface!");
    else
        LOG("\nSuccessfully created a surface!");

#elif defined(__APPLE__)
    void* nsview = reinterpret_cast<void*>(this->winId());

    extern void* setupMetalLayerForView(void* nsview);
    CAMetalLayer* metalLayer =
        (CAMetalLayer*)setupMetalLayerForView(nsview);

    // setupMetalLayerForView(nsview);

    VkMetalSurfaceCreateInfoEXT createInfo = {};
    createInfo.sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT;
    // createInfo.pNext = NULL;
    // createInfo.flags = 0;
    createInfo.pLayer = metalLayer; //nsview;

    //std::this_thread::sleep_for(std::chrono::milliseconds(500));  // Small delay to let Metal settle

    // This must happen AFTER the layer is successfully set up
    if (vkCreateMetalSurfaceEXT(instance, &createInfo, nullptr, &surface) != VK_SUCCESS)
        throw std::runtime_error("Failed to create a surface!");
    else
        LOG("Successfully created a surface!");
#endif
}

void Renderer::pickPhysicalDevice()
{
    uint32_t deviceCount = 0;
    vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr);

    if (deviceCount == 0)
        throw std::runtime_error("failed to find GPUs with Vulkan support!");

    std::vector<VkPhysicalDevice> devices(deviceCount);
    vkEnumeratePhysicalDevices(instance, &deviceCount, devices.data());

    // These lines are a little extended to print out device info for all Vulkan GPUs:
    // Print the names of the physical devices and check if they has required extensions
    int i{ 0 };
    for (const auto& device : devices)
    {
        LOGH("Finding physical devices:");
        VkPhysicalDeviceProperties deviceProperties;
        vkGetPhysicalDeviceProperties(device, &deviceProperties);
        LOGP("Physical Device No.%d, Name: %s", i, deviceProperties.deviceName);
        LOGP("   - Max Vulkan API support: %u.%u.%u",
             VK_VERSION_MAJOR(deviceProperties.apiVersion),
             VK_VERSION_MINOR(deviceProperties.apiVersion),
             VK_VERSION_PATCH(deviceProperties.apiVersion));

        if (isDeviceSuitable(device))
            LOGP("   - %s is a suitable device!", deviceProperties.deviceName);

        else
            LOGP("   - %s is not suitable device", deviceProperties.deviceName);

        i++;
    }

    //This will automatically select the first device that is suitable:
    for (const auto& device : devices)
    {
        if (isDeviceSuitable(device))
        {
            physicalDevice = device;
            VkPhysicalDeviceProperties deviceProperties;
            vkGetPhysicalDeviceProperties(device, &deviceProperties);
            LOGW("Selected physical device:");
            LOGP("   - %s", deviceProperties.deviceName);
            break;
        }
    }

    if (physicalDevice == VK_NULL_HANDLE)
        throw std::runtime_error("failed to find a suitable GPU!");
    else
        LOG("Found suitable GPU");
}

void Renderer::createLogicalDevice()
{
    QueueFamilyIndices indices = findQueueFamilies(physicalDevice);

    std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
    std::set<uint32_t> uniqueQueueFamilies = {indices.graphicsFamily.value(), indices.presentFamily.value()};

    float queuePriority = 1.0f;
    for (uint32_t queueFamily : uniqueQueueFamilies)
    {
        VkDeviceQueueCreateInfo queueCreateInfo{};
        queueCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queueCreateInfo.queueFamilyIndex = queueFamily;
        queueCreateInfo.queueCount = 1;
        queueCreateInfo.pQueuePriorities = &queuePriority;
        queueCreateInfos.push_back(queueCreateInfo);
    }

    VkPhysicalDeviceFeatures deviceFeatures{};

    deviceFeatures.fillModeNonSolid = VK_TRUE;

    VkDeviceCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;

    createInfo.queueCreateInfoCount = static_cast<uint32_t>(queueCreateInfos.size());
    createInfo.pQueueCreateInfos = queueCreateInfos.data();

    createInfo.pEnabledFeatures = &deviceFeatures;

    createInfo.enabledExtensionCount = static_cast<uint32_t>(deviceExtensions.size());
    createInfo.ppEnabledExtensionNames = deviceExtensions.data();

    if (enableValidationLayers)
    {
        createInfo.enabledLayerCount = static_cast<uint32_t>(validationLayers.size());
        createInfo.ppEnabledLayerNames = validationLayers.data();
    } else {
        createInfo.enabledLayerCount = 0;
    }

    if (vkCreateDevice(physicalDevice, &createInfo, nullptr, &device) != VK_SUCCESS)
        throw std::runtime_error("failed to create logical device!");
    else
        LOG("Created logical device");

    vkGetDeviceQueue(device, indices.graphicsFamily.value(), 0, &graphicsQueue);
    vkGetDeviceQueue(device, indices.presentFamily.value(), 0, &presentQueue);
}

void Renderer::createSwapChain()
{
    //Get swap chain details so we can pick best settings
    SwapChainSupportDetails swapChainSupport = querySwapChainSupport(physicalDevice);

    //1. Choose best surface format
    VkSurfaceFormatKHR surfaceFormat = chooseSwapSurfaceFormat(swapChainSupport.formats);
    //2. Choose best presentation mode
    VkPresentModeKHR presentMode = chooseSwapPresentMode(swapChainSupport.presentModes);
    //3. Choose swapchain image resolution
    VkExtent2D extent = chooseSwapExtent(swapChainSupport.capabilities);

    //How many images are in the swap chain? Recommended to request at least 1 more than the minimum
    uint32_t imageCount = swapChainSupport.capabilities.minImageCount + 1;
    //Check if image count is greater than the max allowed, clamp to max allowed
    //0 is a special value for maxImageCount that means there is no maximum
    if (swapChainSupport.capabilities.maxImageCount > 0 && imageCount > swapChainSupport.capabilities.maxImageCount)
        imageCount = swapChainSupport.capabilities.maxImageCount;

    //Creation information for the swap chain
    VkSwapchainCreateInfoKHR createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    createInfo.surface = surface;

    createInfo.minImageCount = imageCount;
    createInfo.imageFormat = surfaceFormat.format;
    createInfo.imageColorSpace = surfaceFormat.colorSpace;
    createInfo.imageExtent = extent;
    createInfo.imageArrayLayers = 1;
    createInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

    //Get queue family indices
    QueueFamilyIndices indices = findQueueFamilies(physicalDevice);
    uint32_t queueFamilyIndices[] = {indices.graphicsFamily.value(), indices.presentFamily.value()};

    if (indices.graphicsFamily != indices.presentFamily)
    {
        createInfo.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        createInfo.queueFamilyIndexCount = 2;
        createInfo.pQueueFamilyIndices = queueFamilyIndices;
    } else {
        createInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }

    createInfo.preTransform = swapChainSupport.capabilities.currentTransform;
    createInfo.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    createInfo.presentMode = presentMode;
    createInfo.clipped = VK_TRUE;

    if (vkCreateSwapchainKHR(device, &createInfo, nullptr, &swapChain) != VK_SUCCESS)
        throw std::runtime_error("failed to create swap chain!");
    else
        LOG("Created swap chain");

    //Get swap chain images (first count, then values)
    vkGetSwapchainImagesKHR(device, swapChain, &imageCount, nullptr);
    swapChainImages.resize(imageCount);
    vkGetSwapchainImagesKHR(device, swapChain, &imageCount, swapChainImages.data());

    LOGP(" - swapChainImageCount %d:", imageCount);

    //Store for later use
    swapChainImageFormat = surfaceFormat.format;
    swapChainExtent = extent;
}

void Renderer::createImageViews()
{
    swapChainImageViews.resize(swapChainImages.size());

    for (size_t i = 0; i < swapChainImages.size(); i++)
    {
        VkImageViewCreateInfo createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        createInfo.image = swapChainImages[i];
        createInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        createInfo.format = swapChainImageFormat;
        createInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
        createInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
        createInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
        createInfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
        createInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        createInfo.subresourceRange.baseMipLevel = 0;
        createInfo.subresourceRange.levelCount = 1;
        createInfo.subresourceRange.baseArrayLayer = 0;
        createInfo.subresourceRange.layerCount = 1;

        if (vkCreateImageView(device, &createInfo, nullptr, &swapChainImageViews[i]) != VK_SUCCESS)
            throw std::runtime_error("failed to create image views!");
        else
            LOG("Created image views!");
    }
}

void Renderer::createRenderPass()
{
    VkAttachmentDescription colorAttachment{};
    colorAttachment.format = swapChainImageFormat;
    colorAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
    colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    colorAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    colorAttachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference colorAttachmentRef{};
    colorAttachmentRef.attachment = 0;
    colorAttachmentRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorAttachmentRef;

    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.srcAccessMask = 0;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo renderPassInfo{};
    renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    renderPassInfo.attachmentCount = 1;
    renderPassInfo.pAttachments = &colorAttachment;
    renderPassInfo.subpassCount = 1;
    renderPassInfo.pSubpasses = &subpass;
    renderPassInfo.dependencyCount = 1;
    renderPassInfo.pDependencies = &dependency;

    if (vkCreateRenderPass(device, &renderPassInfo, nullptr, &renderPass) != VK_SUCCESS)
        throw std::runtime_error("failed to create render pass!");
    else
        LOG("create render pass!");
}

void Renderer::createGraphicsPipeline()
{
    auto vertShaderCode = readFile(PATH + "Shaders/vert.spv");
    auto fragShaderCode = readFile(PATH + "Shaders/frag.spv");

    LOGH("Vertex shader:");
    VkShaderModule vertShaderModule = createShaderModule(vertShaderCode);
    LOGH("Fragment shader:");
    VkShaderModule fragShaderModule = createShaderModule(fragShaderCode);

    VkPipelineShaderStageCreateInfo vertShaderStageInfo{};
    vertShaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    vertShaderStageInfo.stage = VK_SHADER_STAGE_VERTEX_BIT;
    vertShaderStageInfo.module = vertShaderModule;
    vertShaderStageInfo.pName = "main";

    VkPipelineShaderStageCreateInfo fragShaderStageInfo{};
    fragShaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    fragShaderStageInfo.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    fragShaderStageInfo.module = fragShaderModule;
    fragShaderStageInfo.pName = "main";

    VkPipelineShaderStageCreateInfo shaderStages[] = {vertShaderStageInfo, fragShaderStageInfo};

    const auto bindingDescription = PointVertex::getBindingDescription();
    const auto attributeDescriptions = PointVertex::getAttributeDescriptions();

    VkPipelineVertexInputStateCreateInfo vertexInputInfo{};
    vertexInputInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertexInputInfo.vertexBindingDescriptionCount = 1;
    vertexInputInfo.pVertexBindingDescriptions = &bindingDescription;
    vertexInputInfo.vertexAttributeDescriptionCount =
        static_cast<uint32_t>(attributeDescriptions.size());
    vertexInputInfo.pVertexAttributeDescriptions = attributeDescriptions.data();

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
    inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    inputAssembly.primitiveRestartEnable = VK_FALSE;

    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer{};
    rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterizer.depthClampEnable = VK_FALSE;
    rasterizer.rasterizerDiscardEnable = VK_FALSE;
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.lineWidth = 1.0f;                    // set to wider lines if using VK_POLYGON_MODE_LINE
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_CLOCKWISE; // VK_FRONT_FACE_COUNTER_CLOCKWISE
    rasterizer.depthBiasEnable = VK_FALSE;

    VkPipelineMultisampleStateCreateInfo multisampling{};
    multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisampling.sampleShadingEnable = VK_FALSE;
    multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState colorBlendAttachment{};
    colorBlendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    colorBlendAttachment.blendEnable = VK_FALSE;

    VkPipelineColorBlendStateCreateInfo colorBlending{};
    colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlending.logicOpEnable = VK_FALSE;
    colorBlending.logicOp = VK_LOGIC_OP_COPY;
    colorBlending.attachmentCount = 1;
    colorBlending.pAttachments = &colorBlendAttachment;
    colorBlending.blendConstants[0] = 0.0f;
    colorBlending.blendConstants[1] = 0.0f;
    colorBlending.blendConstants[2] = 0.0f;
    colorBlending.blendConstants[3] = 0.0f;

    std::vector<VkDynamicState> dynamicStates = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR
    };
    VkPipelineDynamicStateCreateInfo dynamicState{};
    dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamicState.dynamicStateCount = static_cast<uint32_t>(dynamicStates.size());
    dynamicState.pDynamicStates = dynamicStates.data();

    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = 0;

    VkPushConstantRange pushConstantRange{};
    pushConstantRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pushConstantRange.offset = 0;
    pushConstantRange.size = sizeof(PushConstants);

    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &pushConstantRange;

    if (vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &pipelineLayout) != VK_SUCCESS)
        throw std::runtime_error("failed to create pipeline layout!");
    else
        LOG("create pipeline layout!");

    VkGraphicsPipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = shaderStages;
    pipelineInfo.pVertexInputState = &vertexInputInfo;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisampling;
    pipelineInfo.pColorBlendState = &colorBlending;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = pipelineLayout;
    pipelineInfo.renderPass = renderPass;
    pipelineInfo.subpass = 0;
    pipelineInfo.basePipelineHandle = VK_NULL_HANDLE;

    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &graphicsPipeline) != VK_SUCCESS)
        throw std::runtime_error("failed to create graphics pipeline!");
    else
        LOG("create graphics pipeline!");

    vkDestroyShaderModule(device, fragShaderModule, nullptr);
    vkDestroyShaderModule(device, vertShaderModule, nullptr);
}

void Renderer::createFramebuffers()
{
    swapChainFramebuffers.resize(swapChainImageViews.size());

    for (size_t i = 0; i < swapChainImageViews.size(); i++)
    {
        VkImageView attachments[] = {
            swapChainImageViews[i]
        };

        VkFramebufferCreateInfo framebufferInfo{};
        framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        framebufferInfo.renderPass = renderPass;
        framebufferInfo.attachmentCount = 1;
        framebufferInfo.pAttachments = attachments;
        framebufferInfo.width = swapChainExtent.width;
        framebufferInfo.height = swapChainExtent.height;
        framebufferInfo.layers = 1;

        if (vkCreateFramebuffer(device, &framebufferInfo, nullptr, &swapChainFramebuffers[i]) != VK_SUCCESS)
            throw std::runtime_error("failed to create framebuffer!");
        else
            LOG("create framebuffer!");
    }
}

void Renderer::createCommandPool()
{
    QueueFamilyIndices queueFamilyIndices = findQueueFamilies(physicalDevice);

    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = queueFamilyIndices.graphicsFamily.value();

    if (vkCreateCommandPool(device, &poolInfo, nullptr, &commandPool) != VK_SUCCESS)
        throw std::runtime_error("failed to create command pool!");
    else
        LOG("create command pool!");
}

void Renderer::createCommandBuffers()
{
    commandBuffers.resize(MAX_FRAMES_IN_FLIGHT);

    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = commandPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = (uint32_t) commandBuffers.size();

    if (vkAllocateCommandBuffers(device, &allocInfo, commandBuffers.data()) != VK_SUCCESS)
        throw std::runtime_error("failed to allocate command buffers!");
    else
        LOG("allocate command buffers!");
}


void Renderer::recordCommandBuffer(
    VkCommandBuffer commandBuffer,
    uint32_t imageIndex)

{
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;

    if (vkBeginCommandBuffer(commandBuffer, &beginInfo) != VK_SUCCESS)
        throw std::runtime_error("failed to begin recording command buffer!");

    VkRenderPassBeginInfo renderPassInfo{};
    renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    renderPassInfo.renderPass = renderPass;
    renderPassInfo.framebuffer = swapChainFramebuffers[imageIndex];
    renderPassInfo.renderArea.offset = {0, 0};
    renderPassInfo.renderArea.extent = swapChainExtent;

    VkClearValue clearColor = {{{0.1f, 0.1f, 0.1f, 1.0f}}};
    renderPassInfo.clearValueCount = 1;
    renderPassInfo.pClearValues = &clearColor;

    vkCmdBeginRenderPass(commandBuffer, &renderPassInfo, VK_SUBPASS_CONTENTS_INLINE);

    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, graphicsPipeline);

    VkViewport viewport{};
    viewport.x = 0.0f;
    viewport.y = 0.0f;
    viewport.width = (float) swapChainExtent.width;
    viewport.height = (float) swapChainExtent.height;
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    vkCmdSetViewport(commandBuffer, 0, 1, &viewport);

    VkRect2D scissor{};
    scissor.offset = {0, 0};
    scissor.extent = swapChainExtent;
    vkCmdSetScissor(commandBuffer, 0, 1, &scissor);

    VkBuffer vertexBuffers[] = {pointVertexBuffer};
    VkDeviceSize offsets[] = {0};
    vkCmdBindVertexBuffers(commandBuffer, 0, 1, vertexBuffers, offsets);

    vkCmdBindIndexBuffer(commandBuffer,triangleIndexBuffer,0,VK_INDEX_TYPE_UINT32);

    const float aspectRatio =
        static_cast<float>(swapChainExtent.width) /
        static_cast<float>(swapChainExtent.height);

    // Camera positioned above and in front of the normalized terrain.
    const glm::vec3 cameraPosition(0.0f, 14.0f, 24.0f);
    const glm::vec3 cameraTarget(0.0f, 2.5f, 0.0f);
    const glm::vec3 cameraUp(0.0f, 1.0f, 0.0f);

    const glm::mat4 view = glm::lookAt(
        cameraPosition,
        cameraTarget,
        cameraUp);

    glm::mat4 projection = glm::perspective(
        glm::radians(45.0f),
        aspectRatio,
        0.1f,
        100.0f);

    // GLM uses an inverted Y convention compared with Vulkan clip space.
    projection[1][1] *= -1.0f;

    PushConstants pushConstants{};
    pushConstants.viewProjection = projection * view;

    vkCmdPushConstants(
        commandBuffer,
        pipelineLayout,
        VK_SHADER_STAGE_VERTEX_BIT,
        0,
        sizeof(PushConstants),
        &pushConstants);

    vkCmdDrawIndexed(
        commandBuffer,
        static_cast<uint32_t>(triangleIndices.size()),
        1,
        0,
        0,
        0);
    //draw the yellow ball trace
    if (!ballTraceVertices.empty())
    {
        VkBuffer traceVertexBuffers[] =
            {
                ballTraceVertexBuffer
            };

        VkDeviceSize traceOffsets[] = {0};

        vkCmdBindVertexBuffers(commandBuffer,0,1,traceVertexBuffers,traceOffsets);
        vkCmdDraw(commandBuffer,static_cast<uint32_t>(ballTraceVertices.size()),1,0,0);
    }

    //this draws the cyan trace of the second ball
    if (!secondBallTraceVertices.empty())
    {
        VkBuffer secondTraceVertexBuffers[] ={secondBallTraceVertexBuffer};
        VkDeviceSize secondTraceOffsets[] ={0};

        vkCmdBindVertexBuffers(commandBuffer,0,1,secondTraceVertexBuffers,secondTraceOffsets);
        vkCmdDraw(commandBuffer,static_cast<uint32_t>(secondBallTraceVertices.size()),1,0,0);
    }
    //this draws the ball
    VkBuffer ballVertexBuffers[] = {ballVertexBuffer};
    VkDeviceSize ballOffsets[] = {0};

    vkCmdBindVertexBuffers(commandBuffer,0,1,ballVertexBuffers,ballOffsets);
    vkCmdBindIndexBuffer(commandBuffer,ballIndexBuffer,0,VK_INDEX_TYPE_UINT32);

    vkCmdDrawIndexed(
        commandBuffer,
        static_cast<uint32_t>(ballIndices.size()),
        1,
        0,
        0,
        0);

    //this draws the second ball using the same sphere index buffer
    VkBuffer secondBallVertexBuffers[] ={secondBallVertexBuffer};
    VkDeviceSize secondBallOffsets[] = {0};

    vkCmdBindVertexBuffers(commandBuffer,0,1,secondBallVertexBuffers,secondBallOffsets);
    vkCmdBindIndexBuffer(commandBuffer,ballIndexBuffer,0,VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(commandBuffer,static_cast<uint32_t>(ballIndices.size()),1,0,0,0);


    //this draws the B-spline only when it is enabled with the B key.
    if (showSplineSurface)
    {
        VkBuffer splineVertexBuffers[] ={splineVertexBuffer};

        VkDeviceSize splineOffsets[] ={0};
        vkCmdBindVertexBuffers(commandBuffer,0,1,splineVertexBuffers,splineOffsets);
        vkCmdBindIndexBuffer(commandBuffer,splineIndexBuffer,0,VK_INDEX_TYPE_UINT32);

        vkCmdDrawIndexed(commandBuffer,static_cast<uint32_t>(splineIndices.size()),1,0,0,0);
    }


    vkCmdEndRenderPass(commandBuffer);

    if (vkEndCommandBuffer(commandBuffer) != VK_SUCCESS)
        {
        throw std::runtime_error("failed to record command buffer!");
    // else
    // LOG("recorded command buffer!"); //spams the log
}
}

void Renderer::createSyncObjects()
{
    imageAvailableSemaphores.resize(MAX_FRAMES_IN_FLIGHT);
    renderFinishedSemaphores.resize(MAX_FRAMES_IN_FLIGHT);
    inFlightFences.resize(MAX_FRAMES_IN_FLIGHT);

    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

    for (size_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++)
    {
        if (vkCreateSemaphore(device, &semaphoreInfo, nullptr, &imageAvailableSemaphores[i]) != VK_SUCCESS ||
            vkCreateSemaphore(device, &semaphoreInfo, nullptr, &renderFinishedSemaphores[i]) != VK_SUCCESS ||
            vkCreateFence(device, &fenceInfo, nullptr, &inFlightFences[i]) != VK_SUCCESS)
        {
            throw std::runtime_error("failed to create synchronization objects for a frame!");
        }
        else
            LOGP("create synchronization objects for frame %d", i);
    }
}

void Renderer::drawFrame()
{
    vkWaitForFences(device, 1, &inFlightFences[currentFrame], VK_TRUE, UINT64_MAX);

    const auto currentTime =std::chrono::steady_clock::now();
    float deltaTime =std::chrono::duration<float>(currentTime - previousFrameTime).count();

    previousFrameTime = currentTime;

    //this avoids a very large movement after pausing or debugging
    if (deltaTime > 0.033f)
    {
        deltaTime = 0.033f;
    }

    updateBallSimulation(deltaTime);
    updateSecondBallSimulation(deltaTime);
    resolveBallToBallCollision();

    //this records the final positions after every collision
    updateBallTrace();
    updateSecondBallTrace();

    uint32_t imageIndex;
    VkResult result = vkAcquireNextImageKHR(device, swapChain, UINT64_MAX, imageAvailableSemaphores[currentFrame], VK_NULL_HANDLE, &imageIndex);

    if (result == VK_ERROR_OUT_OF_DATE_KHR)
    {
        recreateSwapChain();
        return;
    } else if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
        throw std::runtime_error("failed to acquire swap chain image!");
    }

    vkResetFences(device, 1, &inFlightFences[currentFrame]);

    vkResetCommandBuffer(commandBuffers[currentFrame], /*VkCommandBufferResetFlagBits*/ 0);
    recordCommandBuffer(commandBuffers[currentFrame], imageIndex);

    VkSubmitInfo submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;

    VkSemaphore waitSemaphores[] = {imageAvailableSemaphores[currentFrame]};
    VkPipelineStageFlags waitStages[] = {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT};
    submitInfo.waitSemaphoreCount = 1;
    submitInfo.pWaitSemaphores = waitSemaphores;
    submitInfo.pWaitDstStageMask = waitStages;

    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &commandBuffers[currentFrame];

    VkSemaphore signalSemaphores[] = {renderFinishedSemaphores[currentFrame]};
    submitInfo.signalSemaphoreCount = 1;
    submitInfo.pSignalSemaphores = signalSemaphores;

    if (vkQueueSubmit(graphicsQueue, 1, &submitInfo, inFlightFences[currentFrame]) != VK_SUCCESS)
        throw std::runtime_error("failed to submit draw command buffer!");

    VkPresentInfoKHR presentInfo{};
    presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;

    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = signalSemaphores;

    VkSwapchainKHR swapChains[] = {swapChain};
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = swapChains;

    presentInfo.pImageIndices = &imageIndex;

    result = vkQueuePresentKHR(presentQueue, &presentInfo);

    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR || framebufferResized)
    {
        framebufferResized = false;
        recreateSwapChain();
    } else if (result != VK_SUCCESS) {
        throw std::runtime_error("failed to present swap chain image!");
    }

    currentFrame = (currentFrame + 1) % MAX_FRAMES_IN_FLIGHT;
}

void Renderer::initializeSplineControlPoints()
{
    splineControlPoints.clear();

    splineControlPointCountU = 4;
    splineControlPointCountV = 3;
    splineDegree = 2;

    // X and Z locations where the LAS terrain is sampled.
    const std::array<float, 4> sampleX{
        -6.0f, -2.0f, 2.0f, 6.0f
    };

    const std::array<float, 3> sampleZ{
        -5.0f, 0.0f, 5.0f
    };

    // Store one V row at a time.
    for (float z : sampleZ)
    {
        for (float x : sampleX)
        {
            uint32_t triangleIndex = 0;
            glm::vec3 barycentricCoordinates{0.0f};

            float terrainHeight = 0.0f;

            // Find the LAS-terrain triangle underneath this XZ position.
            if (findTriangleAtPosition(
                    x,
                    z,
                    triangleIndex,
                    barycentricCoordinates))
            {
                terrainHeight =
                    calculateSurfaceHeight(
                        triangleIndex,
                        barycentricCoordinates);
            }
            else
            {
                //use the nearest LAS terrain vertex.
                float nearestDistanceSquared =
                    std::numeric_limits<float>::max();

                for (const PointVertex& vertex : pointVertices)
                {
                    const float deltaX =
                        vertex.position.x - x;

                    const float deltaZ =
                        vertex.position.z - z;

                    const float distanceSquared =
                        deltaX * deltaX + deltaZ * deltaZ;

                    if (distanceSquared < nearestDistanceSquared)
                    {
                        nearestDistanceSquared = distanceSquared;
                        terrainHeight = vertex.position.y;
                    }
                }
            }

            // Slight offset prevents the pink spline from overlapping exactly with the blue terrain wireframe.
            splineControlPoints.push_back(
                glm::vec3(
                    x,
                    terrainHeight + 0.15f,
                    z));
        }
    }

    mLogger
        << "LAS-derived spline control points initialized: "
        << splineControlPoints.size()
        << endl;
}

void Renderer::initializeSplineKnotVectors()
{

    splineKnotVectorU = {0.0f, 0.0f, 0.0f,1.0f,2.0f, 2.0f, 2.0f};
    splineKnotVectorV = {0.0f, 0.0f, 0.0f,1.0f, 1.0f, 1.0f};

    mLogger << "Spline knot vectors initialized."<< endl;
}

uint32_t Renderer::findSplineKnotInterval(
    const std::vector<float>& knotVector,
    uint32_t degree,
    uint32_t controlPointCount,
    float parameter) const
{
    //handles the final endpoinr
    if (parameter >= knotVector[controlPointCount])
    {
        return controlPointCount - 1;
    }

    for (uint32_t interval = degree;
         interval < controlPointCount;++interval)
    {
        if (parameter >= knotVector[interval] &&
            parameter < knotVector[interval + 1])
        {
            return interval;
        }
    }

    return degree;
}

std::array<float, 3>
Renderer::computeQuadraticSplineCoefficients(
    float parameter,
    uint32_t knotInterval,
    const std::vector<float>& knotVector) const
{
    const uint32_t mu = knotInterval;

    auto weight =
        [&](uint32_t index, uint32_t degree) -> float
    {
        const float denominator =
            knotVector[index + degree] -
            knotVector[index];

        if (std::abs(denominator) < 0.000001f)
        {
            return 0.0f;
        }

        return
            (parameter - knotVector[index]) /
            denominator;
    };

    const float wMu1 =weight(mu, 1);
    const float wMu2 =weight(mu, 2);
    const float wPrevious2 =weight(mu - 1, 2);

    std::array<float, 3> coefficients{};

    // B_(mu-2),2
    coefficients[0] =
        (1.0f - wMu1) *
        (1.0f - wPrevious2);

    // B_(mu-1),2
    coefficients[1] =
        wMu1 * (1.0f - wMu2) +
        (1.0f - wMu1) * wPrevious2;

    // B_mu,2
    coefficients[2] =wMu1 * wMu2;

    return coefficients;
}

glm::vec3 Renderer::evaluateSplineSurface(
    float u,
    float v) const
{
    const uint32_t intervalU =
        findSplineKnotInterval(splineKnotVectorU, splineDegree,splineControlPointCountU,u);

    const uint32_t intervalV =findSplineKnotInterval(splineKnotVectorV,splineDegree,splineControlPointCountV,v);

    const std::array<float, 3> coefficientsU =
        computeQuadraticSplineCoefficients(u,intervalU,splineKnotVectorU);

    const std::array<float, 3> coefficientsV =
        computeQuadraticSplineCoefficients(v,intervalV,splineKnotVectorV);

    glm::vec3 result(0.0f);

    for (uint32_t localV = 0; localV < 3; ++localV)
    {
        const uint32_t controlV =intervalV - 2 + localV;

        for (uint32_t localU = 0; localU < 3; ++localU)
        {
            const uint32_t controlU =intervalU - 2 + localU;

            const uint32_t controlPointIndex =controlV * splineControlPointCountU +controlU;

            const float combinedWeight =
                coefficientsU[localU] *coefficientsV[localV];

            result +=
                combinedWeight *splineControlPoints[controlPointIndex];
        }
    }

    return result;
}

void Renderer::createSplineSurface()
{
    splineVertices.clear();
    splineIndices.clear();

    const float minimumU =
        splineKnotVectorU[splineDegree];

    const float maximumU =
        splineKnotVectorU[splineControlPointCountU];

    const float minimumV =
        splineKnotVectorV[splineDegree];

    const float maximumV =
        splineKnotVectorV[splineControlPointCountV];

    // Sample the spline surface at regular parameter intervals.
    for (uint32_t row = 0; row < splineSamplesV; ++row)
    {
        const float vFraction =
            static_cast<float>(row) /
            static_cast<float>(splineSamplesV - 1);

        const float v =
            minimumV +
            vFraction * (maximumV - minimumV);

        for (uint32_t column = 0;
             column < splineSamplesU;
             ++column)
        {
            const float uFraction =
                static_cast<float>(column) /
                static_cast<float>(splineSamplesU - 1);

            const float u =
                minimumU +
                uFraction * (maximumU - minimumU);

            PointVertex vertex{};
            vertex.position = evaluateSplineSurface(u, v);

            // Purple/pink colour distinguishes the spline
            // from the blue terrain.
            vertex.color = glm::vec3(
                1.0f,
                0.15f + 0.55f * vFraction,
                0.75f);

            splineVertices.push_back(vertex);
        }
    }

    //two triangles for each sampled grid cell
    for (uint32_t row = 0;
         row < splineSamplesV - 1;
         ++row)
    {
        for (uint32_t column = 0;
             column < splineSamplesU - 1;
             ++column)
        {
            const uint32_t topLeft =
                row * splineSamplesU + column;

            const uint32_t topRight =
                topLeft + 1;

            const uint32_t bottomLeft =
                (row + 1) * splineSamplesU + column;

            const uint32_t bottomRight =
                bottomLeft + 1;

            splineIndices.push_back(topLeft);
            splineIndices.push_back(bottomLeft);
            splineIndices.push_back(topRight);

            splineIndices.push_back(topRight);
            splineIndices.push_back(bottomLeft);
            splineIndices.push_back(bottomRight);
        }
    }

    mLogger << "Spline surface created: "
            << splineVertices.size()
            << " vertices and "
            << splineIndices.size() / 3
            << " triangles."
            << endl;
}

void Renderer::createSplineBuffers()
{
    if (splineVertices.empty() || splineIndices.empty())
    {
        throw std::runtime_error(
            "Cannot create spline buffers because spline geometry is empty.");
    }

    const VkDeviceSize vertexBufferSize =
        sizeof(PointVertex) * splineVertices.size();

    createBuffer(
        vertexBufferSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        splineVertexBuffer,
        splineVertexBufferMemory);

    void* vertexData = nullptr;

    if (vkMapMemory(
            device,
            splineVertexBufferMemory,
            0,
            vertexBufferSize,
            0,
            &vertexData) != VK_SUCCESS)
    {
        throw std::runtime_error(
            "Failed to map spline vertex-buffer memory.");
    }

    std::memcpy(
        vertexData,
        splineVertices.data(),
        static_cast<std::size_t>(vertexBufferSize));

    vkUnmapMemory(device, splineVertexBufferMemory);

    const VkDeviceSize indexBufferSize =
        sizeof(uint32_t) * splineIndices.size();

    createBuffer(
        indexBufferSize,
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        splineIndexBuffer,
        splineIndexBufferMemory);

    void* indexData = nullptr;

    if (vkMapMemory(
            device,
            splineIndexBufferMemory,
            0,
            indexBufferSize,
            0,
            &indexData) != VK_SUCCESS)
    {
        throw std::runtime_error(
            "Failed to map spline index-buffer memory.");
    }

    std::memcpy(indexData,splineIndices.data(),
        static_cast<std::size_t>(indexBufferSize));

    vkUnmapMemory(device, splineIndexBufferMemory);

    mLogger << "Spline Vulkan buffers created."<< endl;
}

VkShaderModule Renderer::createShaderModule(const std::vector<char>& code)
{
    VkShaderModuleCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    createInfo.codeSize = code.size();
    createInfo.pCode = reinterpret_cast<const uint32_t*>(code.data());

    VkShaderModule shaderModule;
    if (vkCreateShaderModule(device, &createInfo, nullptr, &shaderModule) != VK_SUCCESS)
        throw std::runtime_error("failed to create shader module!");
    else
        LOG("create shader module");

    return shaderModule;
}

VkSurfaceFormatKHR Renderer::chooseSwapSurfaceFormat(const std::vector<VkSurfaceFormatKHR>& availableFormats)
{
    for (const auto& availableFormat : availableFormats)
    {
        if (availableFormat.format == VK_FORMAT_B8G8R8A8_SRGB &&
            availableFormat.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
        {
            return availableFormat;
        }
    }

    return availableFormats[0];
}

VkPresentModeKHR Renderer::chooseSwapPresentMode(const std::vector<VkPresentModeKHR>& availablePresentModes)
{
    for (const auto& availablePresentMode : availablePresentModes)
    {
        if (availablePresentMode == VK_PRESENT_MODE_MAILBOX_KHR)
            return availablePresentMode;
    }

    return VK_PRESENT_MODE_FIFO_KHR;
}

VkExtent2D Renderer::chooseSwapExtent(const VkSurfaceCapabilitiesKHR& capabilities)
{
    if (capabilities.currentExtent.width != std::numeric_limits<uint32_t>::max())
        return capabilities.currentExtent;
    else
    {
        //If value can vary, need to set manually
        //Get the size of the render window - Qt style
        //GLFW uses glfwGetFramebufferSize(window, &width, &height);
        int width = this->width();
        int height = this->height();

        VkExtent2D actualExtent = {
            static_cast<uint32_t>(width),
            static_cast<uint32_t>(height)
        };

        actualExtent.width = std::clamp(actualExtent.width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width);
        actualExtent.height = std::clamp(actualExtent.height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height);

        return actualExtent;
    }
}

// Query the supported swap chain details
SwapChainSupportDetails Renderer::querySwapChainSupport(VkPhysicalDevice device)
{
    SwapChainSupportDetails details;

    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(device, surface, &details.capabilities);

    uint32_t formatCount;
    vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &formatCount, nullptr);

    if (formatCount != 0)
    {
        details.formats.resize(formatCount);
        vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &formatCount, details.formats.data());
    }

    uint32_t presentModeCount;
    vkGetPhysicalDeviceSurfacePresentModesKHR(device, surface, &presentModeCount, nullptr);

    if (presentModeCount != 0)
    {
        details.presentModes.resize(presentModeCount);
        vkGetPhysicalDeviceSurfacePresentModesKHR(device, surface, &presentModeCount, details.presentModes.data());
    }

    return details;
}


bool Renderer::isDeviceSuitable(VkPhysicalDevice device)
{
    QueueFamilyIndices indices = findQueueFamilies(device);

    bool extensionsSupported = checkDeviceExtensionSupport(device);

    // Check for basic swapchain support (formats and present modes)
    bool swapChainAdequate = false;
    if (extensionsSupported)
    {
        SwapChainSupportDetails swapChainSupport = querySwapChainSupport(device);
        swapChainAdequate = !swapChainSupport.formats.empty() && !swapChainSupport.presentModes.empty();
    }

    return indices.isComplete() && extensionsSupported && swapChainAdequate;
}

bool Renderer::checkDeviceExtensionSupport(VkPhysicalDevice device)
{
    uint32_t extensionCount;
    vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);

    std::vector<VkExtensionProperties> availableExtensions(extensionCount);
    vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, availableExtensions.data());

    std::set<std::string> requiredExtensions(deviceExtensions.begin(), deviceExtensions.end());

    for (const auto& extension : availableExtensions)
    {
        requiredExtensions.erase(extension.extensionName);
    }

    return requiredExtensions.empty();
}

QueueFamilyIndices Renderer::findQueueFamilies(VkPhysicalDevice device)
{
    QueueFamilyIndices indices;

    uint32_t queueFamilyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, nullptr);

    std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, queueFamilies.data());

    int i = 0;
    for (const auto& queueFamily : queueFamilies)
    {
        if (queueFamily.queueFlags & VK_QUEUE_GRAPHICS_BIT)
            indices.graphicsFamily = i;

        VkBool32 presentSupport = false;
        vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface, &presentSupport);

        if (presentSupport)
            indices.presentFamily = i;

        // MacOS MoltenVK automatically supports presentation on the same queue as graphics
        if (indices.isComplete())
            break;

        i++;
    }

    return indices;
}



std::vector<const char *> Renderer::getRequiredExtensions()
{
    //To finsih of the createInfo struct, we need to set up some more data
    //Since we don't use GLFW, this part is a little more verbose
    //GLFW hides parts of this.

    //Create a vector to hold the extensions
    std::vector<const char*> extensions = std::vector<const char*>();

    uint32_t extensionCount{ 0 };
    VkResult result = vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr);
    if (result != VK_SUCCESS)
        qWarning("Failed to enumerate Vulkan instance extensions!");
    else
        LOGP("\nVulkan instance extension count: %u", extensionCount);

    std::vector<VkExtensionProperties> availableExtensions(extensionCount);
    vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, availableExtensions.data());

    // Log all available extensions
    LOG("Available Vulkan extensions:");
    for (const auto& ext : availableExtensions)
        LOG(ext.extensionName);

    extensions.push_back("VK_KHR_surface");

#ifdef _WIN32
    extensions.push_back("VK_KHR_win32_surface");	// Only on Windows

#elif defined(Q_OS_LINUX)
    instanceExtensions.push_back("VK_KHR_xcb_surface");		// or xlib_surface, depending on your Qt build

#elif defined(__APPLE__)
    extensions.push_back("VK_MVK_macos_surface");
    extensions.push_back("VK_MVK_moltenvk");
    //extensions.push_back("VK_EXT_METAL_SURFACE_EXTENSION_NAME");
#endif

    // If validation is enabled, add extension to report validation debug info
    if (enableValidationLayers)
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

    return extensions;
}

bool Renderer::checkValidationLayerSupport()
{
    uint32_t layerCount;
    vkEnumerateInstanceLayerProperties(&layerCount, nullptr);

    std::vector<VkLayerProperties> availableLayers(layerCount);
    vkEnumerateInstanceLayerProperties(&layerCount, availableLayers.data());

    for (const char* layerName : validationLayers)
    {
        bool layerFound = false;

        for (const auto& layerProperties : availableLayers)
        {
            if (strcmp(layerName, layerProperties.layerName) == 0)
            {
                layerFound = true;
                break;
            }
        }

        if (!layerFound)
            return false;
    }

    return true;
}

VkBool32 Renderer::debugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
                                 VkDebugUtilsMessageTypeFlagsEXT messageType,
                                 const VkDebugUtilsMessengerCallbackDataEXT *pCallbackData,
                                 void *pUserData)
{
    std::cerr << "validation layer: " << pCallbackData->pMessage << std::endl;

    return VK_FALSE;
}

// ***** Qt specific functions: *****

void Renderer::exposeEvent(QExposeEvent *event)
{
//Called also on resize
#ifdef _WIN32   // These lines does not work on macOS so need this test
    LOG("exposeEvent called");
    if (isExposed())
        drawFrame();			//actual drawing
#endif
}

void Renderer::resizeEvent(QResizeEvent *event)
{
    LOGH("resizeEvent called");
    if (isExposed())
        drawFrame();			//actual drawing
}

bool Renderer::event(QEvent *event)
{
    if (event->type() == QEvent::UpdateRequest && isExposed())
    {
        drawFrame();
        requestUpdate();    // Tells Qt to draw next frame
        return true;
    }

    return QWindow::event(event);
}

void Renderer::keyPressEvent(QKeyEvent *event)
{
    glm::vec2 movement{0.0f};

    switch (event->key())
    {
    case Qt::Key_W:
        movement.y -= ballStartMoveStep;
        break;

    case Qt::Key_S:
        movement.y += ballStartMoveStep;
        break;

    case Qt::Key_A:
        movement.x -= ballStartMoveStep;
        break;

    case Qt::Key_D:
        movement.x += ballStartMoveStep;
        break;

    case Qt::Key_B:
        showSplineSurface = !showSplineSurface;

        mLogger<< (showSplineSurface ? "B-spline surface shown.": "B-spline surface hidden.")<< endl;

        event->accept();
        requestUpdate();
        return;

    case Qt::Key_E:
        placeBallAtStartPosition();
        event->accept();
        requestUpdate();
        return;

    default:
        // Preserve the existing MainWindow controls.
        if (mMainWindow)
        {
            mMainWindow->keyPressEvent(event);
        }
        return;
    }

    const glm::vec2 previousStartPosition = ballStartXZ;

    ballStartXZ += movement;

    // Reject positions outside the triangulated LAS terrain.
    if (!placeBallAtStartPosition())
    {
        ballStartXZ = previousStartPosition;
        placeBallAtStartPosition();
    }

    event->accept();
    requestUpdate();
}

void Renderer::setMainWindow(MainWindow *mainWindowIn)
{
    mMainWindow = mainWindowIn;
}
