// Stand-alone smoke test for the modern renderer.
//
// It compiles the real shaders, creates the real off-screen target, renders a
// couple of instanced cubes with a shadow casting light and writes the result
// to smoke.png.  This is a development tool: it catches GLSL errors, layout
// mismatches and framebuffer problems without having to start CoppeliaSim.
//
// No Qt and no window system: the context comes from the same platform backend
// the plugin uses, which is what makes this runnable on a headless build slave.
//
// Build:  qmake && nmake -f Makefile.Release   (or: make -f Makefile.Release)

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <vector>

#include "glUtil.h"
#include "log.h"
#include "math3d.h"
#include "offscreenContext.h"
#include "offscreenTarget.h"
#include "pngWriter.h"
#include "renderSettings.h"
#include "sceneRenderer.h"
#include "sceneTypes.h"

using namespace modern;

namespace
{

// Mirrors CoppeliaSim's layout exactly: 8 shared positions addressed through
// the index list, but normals and texture coordinates per *triangle corner*
// (36 of each) in index order.  Using 8 positions is what makes this test
// meaningful: with the positions deduplicated, a renderer that indexed the
// normals by vertex instead of by corner would read the wrong values and shade
// the faces incorrectly.
void buildCube(std::vector<float>& positions, std::vector<float>& normals,
               std::vector<float>& uvs, std::vector<int>& indices)
{
    const Vec3 corners[8] = {
        {-1, -1, -1}, {1, -1, -1}, {1, 1, -1}, {-1, 1, -1},
        {-1, -1, 1},  {1, -1, 1},  {1, 1, 1},  {-1, 1, 1},
    };

    struct Face
    {
        Vec3 normal;
        int corner[4];
    };

    // Counter-clockwise when seen from outside.
    const Face faces[6] = {
        {{0, 0, 1}, {4, 5, 6, 7}},
        {{0, 0, -1}, {1, 0, 3, 2}},
        {{1, 0, 0}, {5, 1, 2, 6}},
        {{-1, 0, 0}, {0, 4, 7, 3}},
        {{0, 1, 0}, {7, 6, 2, 3}},
        {{0, -1, 0}, {0, 1, 5, 4}},
    };

    const Vec2 texCoords[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    const int localIndices[6] = {0, 1, 2, 0, 2, 3};

    for (const Vec3& corner : corners)
    {
        positions.push_back(corner.x());
        positions.push_back(corner.y());
        positions.push_back(corner.z());
    }

    for (const Face& face : faces)
    {
        // normals and uvs: one per corner, in index order
        for (int k = 0; k < 6; ++k)
        {
            const int i = localIndices[k];
            indices.push_back(face.corner[i]);
            normals.push_back(face.normal.x());
            normals.push_back(face.normal.y());
            normals.push_back(face.normal.z());
            uvs.push_back(texCoords[i].x());
            uvs.push_back(texCoords[i].y());
        }
    }
}

CameraData makeCamera(int width, int height, const Vec3& eye, const Vec3& target, const Vec3& up,
                      bool perspective, float verticalFovDegrees)
{
    CameraData camera;
    camera.width = width;
    camera.height = height;
    camera.perspective = perspective;
    camera.nearPlane = 0.1f;
    camera.farPlane = 50.0f;
    camera.eye = eye;
    camera.ambient = Vec3(0.15f, 0.15f, 0.18f);
    camera.backgroundColor = Vec3(0.06f, 0.07f, 0.09f);
    camera.fogEnabled = false;

    camera.view.setToIdentity();
    camera.view.lookAt(eye, target, up);

    camera.projection.setToIdentity();
    const float ratio = float(width) / float(height);
    if (perspective)
        camera.projection.perspective(verticalFovDegrees, ratio, camera.nearPlane,
                                      camera.farPlane);
    else
        camera.projection.ortho(-4.0f, 4.0f, -4.0f / ratio, 4.0f / ratio, camera.nearPlane,
                                camera.farPlane);

    camera.viewProjection = camera.projection * camera.view;
    return camera;
}

LightShadowInfo makeDirectionalLight()
{
    LightShadowInfo light;
    light.type = simLightDirectional;
    light.position = Vec3(2.0f, 6.0f, 3.0f);

    // The light's +Z axis is the propagation direction (CoppeliaSim sets
    // GL_POSITION to -axis[2] for directional lights), so pointing +Z down
    // makes the light shine down onto the ground plane.
    Mat4 pose;
    pose.translate(light.position);
    pose.rotate(115.0f, 1.0f, 0.0f, 0.0f);
    pose.rotate(25.0f, 0.0f, 1.0f, 0.0f);
    light.pose = pose;
    light.direction = Vec3(pose(0, 2), pose(1, 2), pose(2, 2));

    light.diffuse = Vec3(1.0f, 0.97f, 0.9f);
    light.specular = Vec3(1.0f, 1.0f, 1.0f);
    light.constantAttenuation = 1.0f;
    light.linearAttenuation = 0.0f;
    light.quadraticAttenuation = 0.0f;
    light.cutoffAngle = 0.5f;
    light.nearPlane = 0.1f;
    light.farPlane = 30.0f;
    light.orthoSize = 12.0f;
    light.bias = 0.001f;
    light.normalBias = 0.01f;
    light.textureSize = 1024;
    return light;
}

LightShadowInfo makePointLight()
{
    LightShadowInfo light;
    light.type = simLightOmnidirectional;
    light.position = Vec3(-0.6f, 2.2f, -0.4f);
    light.pose.setToIdentity();
    light.pose.translate(light.position);
    light.direction = Vec3(0.0f, 0.0f, 1.0f);
    light.diffuse = Vec3(0.35f, 0.55f, 1.0f);
    light.specular = Vec3(0.8f, 0.9f, 1.0f);
    light.constantAttenuation = 1.0f;
    light.linearAttenuation = 0.14f;
    light.quadraticAttenuation = 0.07f;
    light.nearPlane = 0.05f;
    light.farPlane = 15.0f;
    light.bias = 0.001f;
    light.normalBias = 0.02f;
    light.textureSize = 1024;
    return light;
}

// The rendered image is bottom-up (OpenGL order); PNG is top-down.
void writeFlippedPng(const char* path, const std::vector<unsigned char>& rgb, int width,
                     int height)
{
    const std::size_t stride = std::size_t(width) * 3;
    std::vector<unsigned char> flipped(std::size_t(height) * stride);
    for (int y = 0; y < height; ++y)
    {
        const unsigned char* source = rgb.data() + std::size_t(height - 1 - y) * stride;
        std::copy(source, source + stride, flipped.begin() + std::ptrdiff_t(y) * stride);
    }
    if (!writePng(path, flipped.data(), width, height))
        std::printf("warning: cannot write %s\n", path);
}

// Counts pixels close to an exact colour: the point cloud and oc-tree passes are
// unlit, so their pixels are the authored value.
// Centroid of the pixels matching a colour, in image coordinates.
bool colorCentroid(const std::vector<unsigned char>& rgb, int width, int height, int r, int g,
                   int b, int tolerance, double& outX, double& outY)
{
    double sumX = 0.0;
    double sumY = 0.0;
    int count = 0;
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            const std::size_t i = (std::size_t(y) * width + x) * 3;
            if (std::abs(int(rgb[i]) - r) <= tolerance && std::abs(int(rgb[i + 1]) - g) <= tolerance &&
                std::abs(int(rgb[i + 2]) - b) <= tolerance)
            {
                sumX += x;
                sumY += y;
                ++count;
            }
        }
    }
    if (count == 0)
        return false;
    outX = sumX / count;
    outY = sumY / count;
    return true;
}

// Centroid of the pixels matching a predicate (lit geometry is scaled by the
// lighting, so a hue is used rather than an exact colour).
template <typename Predicate>
bool centroidIf(const std::vector<unsigned char>& rgb, int width, int height, Predicate predicate,
                double& outX, double& outY)
{
    double sumX = 0.0;
    double sumY = 0.0;
    int count = 0;
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            const std::size_t base = (std::size_t(y) * width + x) * 3;
            if (predicate(rgb[base], rgb[base + 1], rgb[base + 2]))
            {
                sumX += x;
                sumY += y;
                ++count;
            }
        }
    }
    if (count == 0)
        return false;
    outX = sumX / count;
    outY = sumY / count;
    return true;
}
// Where a world point lands in the image (the read-back is bottom up, so y is
// flipped here).
bool projectPoint(const Mat4& viewProjection, const Vec3& world, int width, int height,
                  double& outX, double& outY)
{
    const Vec4 clip = viewProjection * Vec4(world, 1.0f);
    if (clip.w() <= 1e-6f)
        return false;
    outX = (double(clip.x() / clip.w()) * 0.5 + 0.5) * width;
    // The read-back buffer is bottom up, so no flip here.
    outY = (double(clip.y() / clip.w()) * 0.5 + 0.5) * height;
    return true;
}
// Counts pixels matching a predicate: lit geometry is scaled by the lighting, so
// the tests look for a hue rather than an exact value.
template <typename Predicate>
int countIf(const std::vector<unsigned char>& rgb, int width, int height, Predicate predicate)
{
    int count = 0;
    for (int i = 0; i < width * height; ++i)
    {
        const std::size_t base = std::size_t(i) * 3;
        if (predicate(rgb[base], rgb[base + 1], rgb[base + 2]))
            ++count;
    }
    return count;
}
int countColor(const std::vector<unsigned char>& rgb, int width, int height, int r, int g, int b,
               int tolerance)
{
    int count = 0;
    for (int i = 0; i < width * height; ++i)
    {
        const int dr = std::abs(int(rgb[std::size_t(i) * 3 + 0]) - r);
        const int dg = std::abs(int(rgb[std::size_t(i) * 3 + 1]) - g);
        const int db = std::abs(int(rgb[std::size_t(i) * 3 + 2]) - b);
        if (dr <= tolerance && dg <= tolerance && db <= tolerance)
            ++count;
    }
    return count;
}
int countNonBackground(const std::vector<unsigned char>& rgb, int width, int height)
{
    int count = 0;
    for (int i = 0; i < width * height; ++i)
    {
        const unsigned char* texel = &rgb[std::size_t(i) * 3];
        if (texel[0] > 30 || texel[1] > 30 || texel[2] > 30)
            ++count;
    }
    return count;
}

} // namespace

int main(int, char**)
{
    RenderSettings settings;
    settings.msaaSamples = 4;
    settings.shadowMapSize = 1024;

    OffscreenContext context;
    if (!context.ensureCreated())
    {
        logError("cannot create the off-screen context");
        return 1;
    }
    std::printf("OpenGL %s (%s)\n", context.versionString().c_str(),
                context.rendererString().c_str());

    if (!context.supportsRequiredVersion())
    {
        logError("OpenGL 3.3 core required");
        return 2;
    }
    if (!context.makeCurrent())
        return 3;

    GLFuncs* gl = context.functions();

    SceneRenderer renderer;
    if (!renderer.initialize(*gl, settings))
    {
        logError("renderer initialisation failed");
        return 4;
    }

    OffscreenTarget target;
    const int width = 480;
    const int height = 320;
    if (!target.create(*gl, width, height, settings))
    {
        logError("cannot create the render target");
        return 5;
    }

    std::vector<float> positions;
    std::vector<float> normals;
    std::vector<float> uvs;
    std::vector<int> indices;
    buildCube(positions, normals, uvs, indices);
    renderer.uploadGeometry(*gl, 1, positions.data(), int(positions.size() / 3), normals.data(),
                            int(normals.size() / 3), uvs.data(), int(uvs.size() / 2),
                            indices.data(), int(indices.size()));

    // A ground plane as a second, flat piece of geometry.
    const float groundPositions[] = {
        -6.0f, 0.0f, -6.0f, 6.0f, 0.0f, -6.0f, 6.0f, 0.0f, 6.0f, -6.0f, 0.0f, 6.0f,
    };
    const float groundNormals[] = {0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0};
    const float groundUvs[] = {0, 0, 1, 0, 1, 1, 0, 0, 1, 0, 1, 1};
    const int groundIndices[] = {0, 2, 1, 0, 3, 2};
    renderer.uploadGeometry(*gl, 2, groundPositions, 4, groundNormals, 6, groundUvs, 6,
                            groundIndices, 6);

    FrameData frame;
    frame.camera = makeCamera(width, height, Vec3(5.5f, 4.5f, 6.5f), Vec3(0.0f, 0.9f, 0.0f),
                              Vec3(0.0f, 1.0f, 0.0f), true, 45.0f);
    frame.lights.push_back(makeDirectionalLight());
    frame.lights.push_back(makePointLight());

    // A marker of every family, so the marker pass is exercised: points, lines,
    // a tube, triangles, the unit primitives, axes and a custom mesh.
    {
        const auto add = [&frame](int type, std::initializer_list<float> points,
                                  std::initializer_list<unsigned char> colors,
                                  std::initializer_list<float> sizes, bool overlay) {
            MarkerItem marker;
            marker.type = type;
            marker.options = (overlay ? markerOptionOverlay : 0);
            marker.transform.setToIdentity();
            marker.points.assign(points.begin(), points.end());
            marker.colors.assign(colors.begin(), colors.end());
            marker.sizes.assign(sizes.begin(), sizes.end());
            const std::size_t itemCount = marker.points.size() / 3;
            marker.quats.assign(itemCount * 4, 0.0f);
            for (std::size_t i = 0; i < itemCount; ++i)
                marker.quats[i * 4 + 3] = 1.0f; // identity quaternion
            frame.markers.push_back(std::move(marker));
        };

        add(markerTypePoints, {2.0f, 2.0f, 2.0f}, {255, 255, 0, 255}, {}, false);
        add(markerTypeLines, {2.0f, 0.0f, 0.0f, 2.0f, 0.0f, -2.0f},
            {255, 0, 0, 255, 0, 255, 0, 255}, {}, false);
        add(markerTypeTriangles, {0.0f, 2.0f, 0.0f, 0.8f, 2.0f, 0.5f, -0.8f, 2.0f, 0.5f},
            {255, 0, 255, 255, 0, 255, 255, 255, 255, 255, 0, 255}, {}, false);
        add(markerTypeCubes, {2.5f, 0.5f, 0.0f}, {255, 128, 0, 255}, {0.5f, 0.5f, 0.5f}, false);

        // Same cube again, flat shaded: the two should read differently.
        {
            MarkerItem flat;
            flat.type = markerTypeSpheres;
            flat.options = markerOptionNotShaded;
            flat.transform.setToIdentity();
            flat.points = {2.5f, 1.5f, 1.5f};
            flat.quats = {0.0f, 0.0f, 0.0f, 1.0f};
            flat.colors = {255, 64, 64, 255};
            flat.sizes = {0.5f, 0.5f, 0.5f};
            frame.markers.push_back(std::move(flat));
        }
        add(markerTypeSpheres, {-2.5f, 0.5f, 1.5f}, {0, 128, 255, 255}, {0.4f, 0.4f, 0.4f}, false);
        add(markerTypeCylinders, {0.0f, 0.5f, 2.5f}, {128, 0, 255, 255}, {0.4f, 0.4f, 0.8f}, false);
        add(markerTypeDiscs, {2.0f, 0.0f, 2.0f}, {0, 255, 128, 255}, {0.6f, 0.6f, 0.6f}, false);
        add(markerTypeSquares, {-2.0f, 0.0f, -2.0f}, {255, 255, 255, 255},
            {0.6f, 0.6f, 0.6f}, false);
        add(markerTypePoints, {1.5f, 3.0f, 1.5f}, {255, 255, 0, 255}, {}, true); // overlay

        // Custom mesh: a unit tetrahedron.
        MarkerItem custom;
        custom.type = markerTypeCustom;
        custom.options = 0;
        // Non-identity frame: a 90 degree turn about Z and an offset.  The
        // tetrahedron hangs at the frame's origin, so a transform applied twice
        // (or not at all) would put it in the wrong place.
        custom.transform.setToIdentity();
        custom.transform.translate(-2.2f, 2.2f, -1.0f);
        custom.transform.rotate(90.0f, 0.0f, 0.0f, 1.0f);
        custom.points = {0.0f, 0.0f, 0.0f};
        custom.quats = {0.0f, 0.0f, 0.0f, 1.0f};
        custom.colors = {255, 0, 128, 255};
        custom.sizes = {0.8f, 0.8f, 0.8f};
        custom.vertices = {0.5f, -0.5f, -0.5f, -0.5f, -0.5f, -0.5f, 0.0f, -0.5f, 0.5f,
                           0.0f, 0.5f, 0.0f};
        custom.indices = {0, 1, 2, 0, 1, 3, 1, 2, 3, 0, 2, 3};
        frame.markers.push_back(std::move(custom));

        {
            MarkerItem plain; // options == 0: pose must be ignored
            plain.type = markerTypeSquares;
            plain.options = 0;
            plain.points = {1.0f, 0.0f, 1.0f};
            plain.quats = {0.0f, 0.0f, 0.0f, 1.0f};
            plain.colors = {200, 200, 0, 255};
            plain.sizes = {0.5f, 0.5f, 0.5f};
            frame.markers.push_back(std::move(plain));
        }
        {
            // Half transparent square over the middle: the alpha channel has to
            // reach the image, so the scene behind must show through it.
            MarkerItem translucent;
            translucent.type = markerTypeSquares;
            translucent.options = 0;
            translucent.points = {0.0f, 2.6f, 0.0f};
            translucent.quats = {-0.70710678f, 0.0f, 0.0f, 0.70710678f};
            translucent.colors = {255, 255, 255, 128};
            translucent.sizes = {3.0f, 3.0f, 1.0f};
            frame.markers.push_back(std::move(translucent));
        }
        {
            MarkerItem flat;
            flat.type = markerTypeCylinders;
            flat.options = markerOptionNotShaded;
            flat.transform.setToIdentity();
            flat.points = {-1.5f, 1.0f, 1.5f};
            flat.quats = {0.0f, 0.0f, 0.0f, 1.0f};
            flat.colors = {90, 220, 90, 255};
            flat.sizes = {0.4f, 0.4f, 0.7f};
            frame.markers.push_back(std::move(flat));
        }
        {
            MarkerItem customNoNormals;
            customNoNormals.type = markerTypeCustom;
            customNoNormals.options = markerOptionNotShaded;
            customNoNormals.transform.setToIdentity();
            customNoNormals.points = {-1.0f, 1.5f, -1.0f};
            customNoNormals.quats = {0.0f, 0.0f, 0.0f, 1.0f};
            customNoNormals.colors = {255, 255, 255, 255};
            customNoNormals.sizes = {0.6f, 0.6f, 0.6f};
            customNoNormals.vertices = {0.5f, -0.5f, -0.5f, -0.5f, -0.5f, -0.5f,
                                        0.0f, -0.5f, 0.5f, 0.0f, 0.5f, 0.0f};
            customNoNormals.indices = {0, 1, 2, 0, 1, 3, 1, 2, 3, 0, 2, 3};
            frame.markers.push_back(std::move(customNoNormals));
        }
    }

    const auto addInstance = [&frame](int meshId, const Vec3& position, const Vec3& scale,
                                      float rotationDegrees, const Vec3& diffuse,
                                      const Vec3& specular, bool translucid, float opacity) {
        DrawItem item;
        item.meshKey = std::uint64_t(meshId);
        item.textureId = 0;
        item.textured = false;
        item.applyMode = simTextureModulate;
        item.cullBackFaces = true;
        item.translucid = translucid;
        item.opacity = opacity;

        item.model.setToIdentity();
        item.model.translate(position);
        item.model.rotate(rotationDegrees, 0.0f, 1.0f, 0.0f);
        item.model.scale(scale);
        item.normalMatrix = item.model.normalMatrix();

        item.material.diffuse = diffuse;
        item.material.specular = specular;
        item.material.shininess = 48.0f;

        item.viewDepth = -(frame.camera.view * Vec4(position, 1.0f)).z();
        frame.items.push_back(item);
    };

    // Mesh 2 is the ground plane and is not a cube: draw it unrotated.
    addInstance(2, Vec3(0.0f, 0.0f, 0.0f), Vec3(1.0f, 1.0f, 1.0f), 0.0f, Vec3(0.55f, 0.55f, 0.6f),
                Vec3(0.05f, 0.05f, 0.05f), false, 1.0f);

    for (int i = 0; i < 5; ++i)
    {
        const float angle = float(i) * 1.1f;
        addInstance(1, Vec3(std::cos(angle) * 1.9f, 0.55f, std::sin(angle) * 1.9f),
                    Vec3(0.55f, 0.55f, 0.55f), float(i) * 17.0f, Vec3(0.85f, 0.35f, 0.25f),
                    Vec3(0.9f, 0.9f, 0.9f), false, 1.0f);
    }

    // One translucent cube on top of the pile.
    addInstance(1, Vec3(0.0f, 1.9f, 0.0f), Vec3(0.7f, 0.7f, 0.7f), 30.0f, Vec3(0.3f, 0.6f, 0.95f),
                Vec3(1.0f, 1.0f, 1.0f), true, 0.45f);

    std::vector<unsigned char> rgb(std::size_t(width) * std::size_t(height) * 3, 0);
    std::vector<float> depth(std::size_t(width) * std::size_t(height), 1.0f);

    // A point cloud and an oc-tree, both with a colour no material uses, so the
    // pixels they produce can be asserted.
    {
        PointCloudItem cloud;
        cloud.positions = {-3.0f, 4.0f, 0.0f, -2.4f, 4.0f, 0.0f, -1.8f, 4.0f, 0.0f,
                           -1.2f, 4.0f, 0.0f, -0.6f, 4.0f, 0.0f};
        cloud.pointSize = 12.0f;
        cloud.handle = 0x1001;
        cloud.transform.setToIdentity();
        for (int i = 0; i < 5; ++i)
        {
            cloud.colors.push_back(0);
            cloud.colors.push_back(255);
            cloud.colors.push_back(255);
            cloud.colors.push_back(255);
        }
        frame.pointClouds.push_back(std::move(cloud));

        OctreeItem octree;
        octree.positions = {2.2f, 4.2f, 0.0f, 2.8f, 4.2f, 0.0f, 2.2f, 4.8f, 0.0f};
        octree.voxelSize = 0.5f;
        octree.handle = 0x1002;
        octree.transform.setToIdentity();
        for (int i = 0; i < 3; ++i)
        {
            octree.colors.push_back(255);
            octree.colors.push_back(0);
            octree.colors.push_back(255);
            octree.colors.push_back(255);
        }
        frame.octrees.push_back(std::move(octree));

        // A posed, realistic octree: thousands of voxels of 0.025 m, turned 90
        // degrees about Z and offset, like an octree that was built elsewhere in
        // the scene.
        OctreeItem big;
        big.handle = 0x1003;
        big.voxelSize = 0.025f;
        big.transform.setToIdentity();
        big.transform.translate(-2.4f, 3.4f, 2.2f);
        big.transform.rotate(90.0f, 0.0f, 0.0f, 1.0f);
        const int side = 16; // 4096 voxels
        for (int z = 0; z < side; ++z)
        {
            for (int y = 0; y < side; ++y)
            {
                for (int x = 0; x < side; ++x)
                {
                    big.positions.push_back(float(x - side / 2) * 0.025f);
                    big.positions.push_back(float(y - side / 2) * 0.025f);
                    big.positions.push_back(float(z - side / 2) * 0.025f);
                    big.colors.push_back(255);
                    big.colors.push_back(128);
                    big.colors.push_back(0);
                    big.colors.push_back(255);
                }
            }
        }
        frame.octrees.push_back(std::move(big));
    }

    renderer.renderFrame(*gl, target, frame, rgb.data(), depth.data(), true, true);

    const SceneRenderer::Statistics& stats = renderer.statistics();
    std::printf("draw calls %d, shadow draw calls %d, instances %d, lights %d, shadow layers %d\n",
                stats.drawCalls, stats.shadowDrawCalls, stats.instances, stats.lights,
                stats.shadowLayers);

    writeFlippedPng("smoke.png", rgb, width, height);

    // Point cloud and oc-tree pixels: cyan and magenta are not used by any
    // material in this scene, so finding them proves both passes ran.
    const int cloudPixels = countColor(rgb, width, height, 0, 255, 255, 6);
    const int voxelPixels = countIf(rgb, width, height, [](unsigned char r, unsigned char g,
                                                          unsigned char b) {
        return r > 70 && b > 70 && g < 45 && std::abs(int(r) - int(b)) < 40;
    });
    const int posedPixels = countIf(rgb, width, height, [](unsigned char r, unsigned char g,
                                                           unsigned char b) {
        return r > 90 && g > 35 && g < 170 && b < 45;
    });
    std::printf("point cloud pixels %d, oc-tree pixels %d, posed oc-tree pixels %d\n", cloudPixels,
                voxelPixels, posedPixels);
    if (posedPixels < 500)
    {
        logError("a posed, large octree did not reach the image");
        return 18;
    }
    if (cloudPixels < 20 || voxelPixels < 200)
    {
        logError("point cloud or oc-tree geometry did not reach the image");
        return 16;
    }

    const int nonBackground = countNonBackground(rgb, width, height);
    float minimumDepth = 1.0f;
    for (float value : depth)
        minimumDepth = std::min(minimumDepth, value);

    std::printf("centre pixel %u %u %u\n", rgb[std::size_t(height / 2) * width * 3 +
                                                  std::size_t(width / 2) * 3],
                rgb[std::size_t(height / 2) * width * 3 + std::size_t(width / 2) * 3 + 1],
                rgb[std::size_t(height / 2) * width * 3 + std::size_t(width / 2) * 3 + 2]);
    std::printf("non background pixels %d of %d\n", nonBackground, width * height);
    std::printf("closest linear depth %.6f\n", minimumDepth);

    // ---- second scenario: orthographic camera, no MSAA, depth prepass ------
    RenderSettings alternativeSettings = settings;
    alternativeSettings.msaaSamples = 0;
    alternativeSettings.depthPrepass = true;
    alternativeSettings.frustumCulling = false;
    alternativeSettings.toneMapping = ToneMapping::Aces;
    alternativeSettings.exposure = 1.2f;

    SceneRenderer alternativeRenderer;
    if (!alternativeRenderer.initialize(*gl, alternativeSettings))
    {
        logError("second renderer initialisation failed");
        return 8;
    }

    OffscreenTarget alternativeTarget;
    if (!alternativeTarget.create(*gl, width, height, alternativeSettings))
    {
        logError("second render target failed");
        return 9;
    }

    alternativeRenderer.uploadGeometry(*gl, 1, positions.data(), int(positions.size() / 3),
                                       normals.data(), int(normals.size() / 3), uvs.data(),
                                       int(uvs.size() / 2), indices.data(), int(indices.size()));
    alternativeRenderer.uploadGeometry(*gl, 2, groundPositions, 4, groundNormals, 6, groundUvs, 6,
                                       groundIndices, 6);

    FrameData alternativeFrame = frame;
    alternativeFrame.camera = makeCamera(width, height, Vec3(0.0f, 10.0f, 10.0f), Vec3(0.0f, 0.0f, 0.0f),
                                         Vec3(0.0f, 1.0f, 0.0f), false, 45.0f);

    std::vector<unsigned char> alternativeRgb(std::size_t(width) * std::size_t(height) * 3, 0);
    alternativeRenderer.renderFrame(*gl, alternativeTarget, alternativeFrame,
                                    alternativeRgb.data(), nullptr, true, false);

    writeFlippedPng("smokeOrtho.png", alternativeRgb, width, height);

    const int alternativeNonBackground = countNonBackground(alternativeRgb, width, height);
    std::printf("ortho / no-MSAA / prepass: non background pixels %d of %d\n",
                alternativeNonBackground, width * height);

    alternativeRenderer.shutdown(*gl);

    // ---- third scenario: colour coded frame --------------------------------
    // The handle bits must reach the read-back image unchanged, which is what a
    // vision sensor in "color coded" mode decodes.
    RenderSettings codedSettings = settings;
    codedSettings.shadowsEnabled = false;

    SceneRenderer codedRenderer;
    if (!codedRenderer.initialize(*gl, codedSettings))
        return 11;

    OffscreenTarget codedTarget;
    if (!codedTarget.create(*gl, width, height, codedSettings))
        return 12;

    codedRenderer.uploadGeometry(*gl, 2, groundPositions, 4, groundNormals, 6, groundUvs, 6,
                                 groundIndices, 6);

    FrameData codedFrame;
    codedFrame.camera = makeCamera(width, height, Vec3(0.0f, 10.0f, 0.0f), Vec3(0.0f, 0.0f, 0.0f),
                                   Vec3(0.0f, 0.0f, 1.0f), true, 45.0f);
    codedFrame.camera.colorCoded = true;

    const int codedHandle = 0x123456;
    DrawItem quad;
    quad.meshKey = 2;
    quad.textureId = 0;
    quad.textured = false;
    quad.applyMode = simTextureModulate;
    quad.cullBackFaces = true;
    quad.handle = codedHandle;
    quad.model.setToIdentity();
    quad.normalMatrix = quad.model.normalMatrix();
    quad.viewDepth = 0.0f;
    codedFrame.items.push_back(quad);

    std::vector<unsigned char> codedRgb(std::size_t(width) * std::size_t(height) * 3, 0);
    codedRenderer.renderFrame(*gl, codedTarget, codedFrame, codedRgb.data(), nullptr, true, false);

    const std::size_t codedCentre = (std::size_t(height) / 2 * width + width / 2) * 3;
    const unsigned char expectedR = static_cast<unsigned char>(codedHandle & 0xFF);
    const unsigned char expectedG = static_cast<unsigned char>((codedHandle >> 8) & 0xFF);
    const unsigned char expectedB = static_cast<unsigned char>((codedHandle >> 16) & 0xFF);
    std::printf("colour coded centre pixel %u %u %u (expect %u %u %u)\n", codedRgb[codedCentre],
                codedRgb[codedCentre + 1], codedRgb[codedCentre + 2], expectedR, expectedG,
                expectedB);

    if (codedRgb[codedCentre] != expectedR || codedRgb[codedCentre + 1] != expectedG ||
        codedRgb[codedCentre + 2] != expectedB)
    {
        logError("colour coded frame did not encode the mesh handle");
        return 13;
    }

    // Same frame, but with a marker covering the middle: markers must be colour
    // coded with their own handle too.
    {
        FrameData markerFrame;
        markerFrame.camera = codedFrame.camera;

        MarkerItem square;
        square.type = markerTypeSquares;
        square.handle = 0x00C0DE;
        square.points = {0.0f, 0.0f, 0.0f};
        // (x, y, z, w), the layout the callback uses: -90 deg about X, so the
        // square (which lies in local XY) faces the camera from above.
        square.quats = {-0.70710678f, 0.0f, 0.0f, 0.70710678f};
        square.sizes = {40.0f, 40.0f, 1.0f};
        markerFrame.markers.push_back(std::move(square));

        std::vector<unsigned char> markerRgb(std::size_t(width) * std::size_t(height) * 3, 0);
        codedRenderer.renderFrame(*gl, codedTarget, markerFrame, markerRgb.data(), nullptr, true,
                                  false);

        const unsigned char markerR = static_cast<unsigned char>(0xC0DE & 0xFF);
        const unsigned char markerG = static_cast<unsigned char>((0xC0DE >> 8) & 0xFF);
        const unsigned char markerB = 0;
        std::printf("colour coded marker pixel %u %u %u (expect %u %u %u)\n",
                    markerRgb[codedCentre], markerRgb[codedCentre + 1],
                    markerRgb[codedCentre + 2], markerR, markerG, markerB);

        if (markerRgb[codedCentre] != markerR || markerRgb[codedCentre + 1] != markerG ||
            markerRgb[codedCentre + 2] != markerB)
        {
            logError("colour coded frame did not encode the marker handle");
            return 14;
        }


    }

    // A colour coded oc-tree: the voxel colour must be its object handle,
    // (0xA0B0 & 255, >> 8 & 255, >> 16 & 255) = (176, 160, 0).
    {
        FrameData voxelFrame;
        voxelFrame.camera = codedFrame.camera;

        OctreeItem voxel;
        voxel.handle = 0x00A0B0;
        voxel.voxelSize = 6.0f;
        voxel.positions = {0.0f, -1.5f, 0.0f};
        voxel.colors = {255, 255, 255, 255};
        voxel.transform.setToIdentity();
        voxelFrame.octrees.push_back(std::move(voxel));

        std::vector<unsigned char> voxelRgb(std::size_t(width) * std::size_t(height) * 3, 0);
        codedRenderer.renderFrame(*gl, codedTarget, voxelFrame, voxelRgb.data(), nullptr, true,
                                  false);

        std::printf("colour coded oc-tree pixel %u %u %u (expect 176 160 0), coded=%d corner=%u %u %u",
                    voxelRgb[codedCentre], voxelRgb[codedCentre + 1], voxelRgb[codedCentre + 2],
                    int(voxelFrame.camera.colorCoded), voxelRgb[0], voxelRgb[1], voxelRgb[2]);
        std::printf("\n");
        if (voxelRgb[codedCentre] != 176 || voxelRgb[codedCentre + 1] != 160 ||
            voxelRgb[codedCentre + 2] != 0)
        {
            logError("colour coded frame did not encode the octree handle");
            return 17;
        }
    }

    // Depth must actually be tested in a colour coded frame: a marker placed
    // behind the quad must be hidden by it instead of being drawn on top.
    {
        FrameData depthFrame;
        depthFrame.camera = codedFrame.camera;
        depthFrame.items.push_back(quad);

        MarkerItem behind;
        behind.type = markerTypeSquares;
        behind.handle = 0x00BEEF;
        behind.points = {0.0f, -2.0f, 0.0f}; // below the ground quad: further away
        behind.quats = {-0.70710678f, 0.0f, 0.0f, 0.70710678f};
        behind.colors = {255, 255, 255, 255};
        behind.sizes = {6.0f, 6.0f, 1.0f};
        depthFrame.markers.push_back(std::move(behind));

        std::vector<unsigned char> depthRgb(std::size_t(width) * std::size_t(height) * 3, 0);
        codedRenderer.renderFrame(*gl, codedTarget, depthFrame, depthRgb.data(), nullptr, true,
                                  false);

        std::printf("colour coded depth test pixel %u %u %u (expect the quad %u %u %u)\n",
                    depthRgb[codedCentre], depthRgb[codedCentre + 1], depthRgb[codedCentre + 2],
                    expectedR, expectedG, expectedB);

        if (depthRgb[codedCentre] != expectedR || depthRgb[codedCentre + 1] != expectedG ||
            depthRgb[codedCentre + 2] != expectedB)
        {
            logError("a marker behind the geometry was drawn in front of it");
            return 15;
        }
    }

    codedRenderer.shutdown(*gl);

    // ---- benchmark ---------------------------------------------------------
    // Attributes the frame cost to the stages, on the same scene and camera.
    // glFinish() is called around every measurement, so GPU work is counted.
    {
        const int benchFrames = 60;

        const auto measure = [&](const RenderSettings& benchSettings, int w, int h, bool readRgb,
                                 bool readDepth, const char* label) {
            SceneRenderer benchRenderer;
            if (!benchRenderer.initialize(*gl, benchSettings))
                return;
            OffscreenTarget benchTarget;
            if (!benchTarget.create(*gl, w, h, benchSettings))
                return;

            // Each renderer owns its geometry cache, so the same meshes have to
            // be uploaded again for the scene to be the real one.
            benchRenderer.uploadGeometry(*gl, 1, positions.data(), int(positions.size() / 3),
                                         normals.data(), int(normals.size() / 3), uvs.data(),
                                         int(uvs.size() / 2), indices.data(), int(indices.size()));
            benchRenderer.uploadGeometry(*gl, 2, groundPositions, 4, groundNormals, 6, groundUvs,
                                         6, groundIndices, 6);

            std::vector<unsigned char> benchRgb(std::size_t(w) * std::size_t(h) * 3, 0);
            std::vector<float> benchDepth(std::size_t(w) * std::size_t(h), 1.0f);

            benchRenderer.renderFrame(*gl, benchTarget, frame, benchRgb.data(), benchDepth.data(),
                                      readRgb, readDepth);
            gl->glFinish();

            // glFinish() after every frame: without a read-back the frame is only
            // queued, so timing without it would measure CPU submission alone.
            const auto start = std::chrono::steady_clock::now();
            for (int i = 0; i < benchFrames; ++i)
            {
                benchRenderer.renderFrame(*gl, benchTarget, frame, benchRgb.data(),
                                          benchDepth.data(), readRgb, readDepth);
                gl->glFinish();
            }
            gl->glFinish();
            const auto end = std::chrono::steady_clock::now();

            const SceneRenderer::Statistics& benchStats = benchRenderer.statistics();
            const double msPerFrame =
                std::chrono::duration<double, std::milli>(end - start).count() / benchFrames;
            std::printf("  %-46s %7.2f ms  (%d draws, %d shadow draws)\n", label, msPerFrame,
                        benchStats.drawCalls, benchStats.shadowDrawCalls);

            benchRenderer.shutdown(*gl);
        };

        std::printf("benchmark, %d frames each:\n", benchFrames);

        RenderSettings noShadows = settings;
        noShadows.shadowsEnabled = false;
        RenderSettings noMsaa = settings;
        noMsaa.msaaSamples = 1;
        RenderSettings nothing = settings;
        nothing.shadowsEnabled = false;
        nothing.msaaSamples = 1;

        for (int size = 0; size < 2; ++size)
        {
            const int w = size == 0 ? width : 1280;
            const int h = size == 0 ? height : 720;
            std::printf(" %dx%d\n", w, h);
            measure(settings, w, h, true, true, "full (shadows, MSAA, colour+depth)");
            measure(noShadows, w, h, true, true, "no shadows");
            measure(noMsaa, w, h, true, true, "no MSAA");
            measure(settings, w, h, true, false, "colour only (no depth read)");
            measure(settings, w, h, false, true, "depth only (no colour read)");
            measure(settings, w, h, false, false, "GPU only: no read-back, finish per frame");
            measure(nothing, w, h, false, false, "GPU only: no shadows, no MSAA, no read-back");
        }
    }


    // The per frame "no shadows" flag (bit 1 of data[29]) must render exactly like
    // a renderer that was built without shadows, and must differ from the shaded
    // image, otherwise the flag does nothing.
    {
        RenderSettings noShadowSettings = settings;
        noShadowSettings.shadowsEnabled = false;

        SceneRenderer noShadowRenderer;
        if (!noShadowRenderer.initialize(*gl, noShadowSettings))
            return 20;
        OffscreenTarget noShadowTarget;
        if (!noShadowTarget.create(*gl, width, height, noShadowSettings))
            return 21;
        noShadowRenderer.uploadGeometry(*gl, 1, positions.data(), int(positions.size() / 3),
                                        normals.data(), int(normals.size() / 3), uvs.data(),
                                        int(uvs.size() / 2), indices.data(), int(indices.size()));
        noShadowRenderer.uploadGeometry(*gl, 2, groundPositions, 4, groundNormals, 6, groundUvs, 6,
                                        groundIndices, 6);

        std::vector<unsigned char> registered(std::size_t(width) * std::size_t(height) * 3, 0);
        noShadowRenderer.renderFrame(*gl, noShadowTarget, frame, registered.data(), nullptr, true,
                                     false);

        // same scene, same renderer settings as the main frame, flag set
        FrameData flagged = frame;
        flagged.camera.shadowsDisabled = true;
        std::vector<unsigned char> fromFlag(std::size_t(width) * std::size_t(height) * 3, 0);
        renderer.renderFrame(*gl, target, flagged, fromFlag.data(), nullptr, true, false);

        std::size_t differing = 0;
        for (std::size_t i = 0; i < registered.size(); ++i)
        {
            const int a = int(registered[i]);
            const int b = int(fromFlag[i]);
            if (std::abs(a - b) > 1)
                ++differing;
        }
        std::size_t comparedToShaded = 0;
        for (std::size_t i = 0; i < registered.size(); ++i)
        {
            if (std::abs(int(registered[i]) - int(rgb[i])) > 1)
                ++comparedToShaded;
        }
        std::printf("no-shadow flag: %zu bytes differ from a shadowless renderer, "
                    "%zu from the shaded image\n",
                    differing, comparedToShaded);
        if (differing > 0 || comparedToShaded < 100)
        {
            logError("the per frame no-shadow flag does not behave like disabled shadows");
            return 22;
        }

        noShadowRenderer.shutdown(*gl);
    }

    // The octree must stay at the same world position whatever the camera does.
    // Two cameras, same frame: the rendered centroid has to follow the projected
    // centre of the octree's world bounding box.
    {
        FrameData probeFrame;
        probeFrame.camera = frame.camera;
        probeFrame.lights = frame.lights;

        OctreeItem probe;
        probe.handle = 0x2001;
        probe.voxelSize = 0.25f;
        probe.transform.setToIdentity();
        probe.transform.translate(-1.0f, 1.5f, 0.0f);
        for (int i = 0; i < 8; ++i)
        {
            probe.positions.push_back(float(i % 2) * 0.5f - 0.25f);
            probe.positions.push_back(float((i / 2) % 2) * 0.5f - 0.25f);
            probe.positions.push_back(float(i / 4) * 0.5f - 0.25f);
            probe.colors.push_back(0);
            probe.colors.push_back(255);
            probe.colors.push_back(0);
            probe.colors.push_back(255);
        }
        probeFrame.octrees.push_back(probe);

        const Vec3 worldCentre(-1.0f, 1.5f, 0.0f);
        const Vec3 cameras[2] = {Vec3(5.5f, 4.5f, 6.5f), Vec3(-6.0f, 3.0f, 4.0f)};
        for (int c = 0; c < 2; ++c)
        {
            probeFrame.camera = makeCamera(width, height, cameras[c], Vec3(0.0f, 0.9f, 0.0f),
                                           Vec3(0.0f, 1.0f, 0.0f), true, 45.0f);

            std::vector<unsigned char> probeRgb(std::size_t(width) * std::size_t(height) * 3, 0);
            renderer.renderFrame(*gl, target, probeFrame, probeRgb.data(), nullptr, true, false);
            probeFrame.camera = makeCamera(width, height, cameras[c], Vec3(0.0f, 0.9f, 0.0f),
                                           Vec3(0.0f, 1.0f, 0.0f), true, 45.0f);
            renderer.renderFrame(*gl, target, probeFrame, probeRgb.data(), nullptr, true, false);

            double shownX = 0.0;
            double shownY = 0.0;
            double expectedX = 0.0;
            double expectedY = 0.0;
            const bool found = centroidIf(probeRgb, width, height,
                                          [](unsigned char r, unsigned char g, unsigned char b) {
                                              // the probe frame holds nothing but the octree, so
                                              // any green dominant pixel belongs to it
                                              return g > 10 && g > r + 4 && g > b + 4;
                                          },
                                          shownX, shownY);
            const bool projected = projectPoint(probeFrame.camera.viewProjection, worldCentre, width,
                                               height, expectedX, expectedY);
            std::printf("camera %d: centroid (%.1f, %.1f), projected (%.1f, %.1f), voxels %d, nonbg %d, coded %d",
                        c, shownX, shownY, expectedX, expectedY, int(probe.positions.size() / 3),
                        countNonBackground(probeRgb, width, height), int(probeFrame.camera.colorCoded));
            std::printf("\n");
            if (!found || !projected || std::abs(shownX - expectedX) > 12.0 ||
                std::abs(shownY - expectedY) > 12.0)
            {
                logError("the octree does not stay at its world position");
                return 19;
            }
        }
    }
    renderer.shutdown(*gl);
    context.doneCurrent();

    if (nonBackground < (width * height) / 10)
    {
        logError("the rendered image is almost empty");
        return 6;
    }
    if (minimumDepth >= 1.0f)
    {
        logError("the depth buffer is empty");
        return 7;
    }
    if (alternativeNonBackground < (width * height) / 10)
    {
        logError("the orthographic image is almost empty");
        return 10;
    }

    std::printf("SMOKE TEST PASSED\n");
    return 0;
}