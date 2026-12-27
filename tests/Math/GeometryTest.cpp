/// @file GeometryTest.cpp
/// @brief Tests for rays, planes, bounds, spheres, and frusta.

#include <NGIN/Math/Geometry.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <limits>
#include <numbers>

using namespace NGIN::Math;

TEST_CASE("Math rays and planes expose fundamental geometric operations", "[Math][Geometry]")
{
    const Ray3D ray {Vector3D {1.0, 2.0, 3.0}, Vector3D {0.0, 0.0, -2.0}};
    CHECK(ray.PointAt(1.5) == Vector3D {1.0, 2.0, 0.0});

    const PlaneD plane = PlaneD::FromPointNormal(Vector3D {0.0, 5.0, 0.0}, Vector3D {0.0, 1.0, 0.0});
    CHECK(plane.SignedDistance(Vector3D {0.0, 8.0, 0.0}) == 3.0);
    const auto planeHit = Intersect(ray, PlaneD::FromPointNormal(Vector3D {0.0, 0.0, 0.0}, Vector3D {0.0, 0.0, 1.0}));
    REQUIRE(planeHit.has_value());
    CHECK(*planeHit == Catch::Approx(1.5));

    const auto triangle = TryPlaneFromTriangle(
            Vector3D {0.0, 0.0, 0.0},
            Vector3D {1.0, 0.0, 0.0},
            Vector3D {0.0, 1.0, 0.0});
    REQUIRE(triangle.has_value());
    CHECK(triangle->Normal() == Vector3D {0.0, 0.0, 1.0});
    CHECK_FALSE(TryPlaneFromTriangle(Vector3D {}, Vector3D {1.0, 0.0, 0.0}, Vector3D {2.0, 0.0, 0.0}).has_value());
}

TEST_CASE("Math axis-aligned bounds expand, contain, and intersect", "[Math][Geometry]")
{
    AABB3D bounds;
    CHECK(bounds.IsEmpty());
    bounds.Expand(Vector3D {2.0, -1.0, 4.0});
    bounds.Expand(Vector3D {-2.0, 3.0, 0.0});
    CHECK(bounds.Minimum() == Vector3D {-2.0, -1.0, 0.0});
    CHECK(bounds.Maximum() == Vector3D {2.0, 3.0, 4.0});
    CHECK(bounds.Center() == Vector3D {0.0, 1.0, 2.0});
    CHECK(bounds.Contains(Vector3D {0.0, 0.0, 1.0}));
    CHECK(bounds.Intersects(AABB3D {Vector3D {1.0, 2.0, 3.0}, Vector3D {5.0, 6.0, 7.0}}));
    CHECK_FALSE(bounds.Intersects(AABB3D {Vector3D {3.0, 4.0, 5.0}, Vector3D {5.0, 6.0, 7.0}}));

    const auto hit = Intersect(Ray3D {Vector3D {-5.0, 1.0, 2.0}, Vector3D {1.0, 0.0, 0.0}}, bounds);
    REQUIRE(hit.has_value());
    CHECK(hit->X() == 3.0);
    CHECK(hit->Y() == 7.0);
    CHECK_FALSE(Intersect(Ray3D {Vector3D {-5.0, 8.0, 2.0}, Vector3D {1.0, 0.0, 0.0}}, bounds).has_value());
}

TEST_CASE("Math spheres contain points and intersect other spheres", "[Math][Geometry]")
{
    const Sphere3D sphere {Vector3D {1.0, 2.0, 3.0}, 2.0};
    CHECK(sphere.Contains(Vector3D {3.0, 2.0, 3.0}));
    CHECK_FALSE(sphere.Contains(Vector3D {3.1, 2.0, 3.0}));
    CHECK(sphere.Intersects(Sphere3D {Vector3D {4.0, 2.0, 3.0}, 1.0}));
    CHECK_FALSE(sphere.Intersects(Sphere3D {Vector3D {4.1, 2.0, 3.0}, 1.0}));

    const auto hit = Intersect(Ray3D {Vector3D {-4.0, 2.0, 3.0}, Vector3D {2.0, 0.0, 0.0}}, sphere);
    REQUIRE(hit.has_value());
    CHECK(*hit == Catch::Approx(1.5));
    CHECK_FALSE(Intersect(Ray3D {Vector3D {-4.0, 8.0, 3.0}, Vector3D {1.0, 0.0, 0.0}}, sphere).has_value());
}

TEST_CASE("Math frusta classify points, spheres, and boxes", "[Math][Geometry][Frustum]")
{
    const Matrix4D projection = Perspective(
            std::numbers::pi / 2.0,
            1.0,
            1.0,
            10.0,
            Handedness::Right,
            ClipDepthRange::ZeroToOne);
    const auto frustum = TryExtractFrustum(projection, ClipDepthRange::ZeroToOne);
    REQUIRE(frustum.has_value());

    CHECK(frustum->Contains(Vector3D {0.0, 0.0, -5.0}));
    CHECK_FALSE(frustum->Contains(Vector3D {0.0, 0.0, 1.0}));
    CHECK(frustum->Intersects(Sphere3D {Vector3D {0.0, 0.0, -9.5}, 1.0}));
    CHECK_FALSE(frustum->Intersects(Sphere3D {Vector3D {20.0, 0.0, -5.0}, 1.0}));
    CHECK(frustum->Intersects(AABB3D {Vector3D {-1.0, -1.0, -6.0}, Vector3D {1.0, 1.0, -4.0}}));
    CHECK_FALSE(frustum->Intersects(AABB3D {Vector3D {20.0, 20.0, -6.0}, Vector3D {21.0, 21.0, -5.0}}));
}

TEST_CASE("Math infinite frusta omit only the redundant far plane", "[Math][Geometry][Frustum]")
{
    constexpr float infinity = std::numeric_limits<float>::infinity();
    const Matrix4F  view     = LookAt(Vector3F {1, 2, 3}, Vector3F {2, 2, 3}, Vector3F {0, 1, 0}, Handedness::Right);
    for (const auto depth: {ClipDepthRange::OneToZero, ClipDepthRange::ZeroToOne, ClipDepthRange::NegativeOneToOne})
    {
        const auto projection = Perspective(1.0F, 1.5F, 0.5F, infinity, Handedness::Right, depth);
        const auto frustum    = TryExtractFrustum(projection * view, depth);
        REQUIRE(frustum.has_value());
        CHECK_FALSE(frustum->HasFarPlane());
        CHECK((*frustum)[FrustumPlane::Near].SignedDistance(Vector3F {1.5F, 2, 3}) == Catch::Approx(0.0).margin(1e-6));
        CHECK_FALSE(frustum->Contains(Vector3F {1.4F, 2, 3}));
        CHECK_FALSE(frustum->Contains(Vector3F {2, 5, 3}));
        CHECK(frustum->Contains(Vector3F {1e12F, 2, 3}));
        CHECK(frustum->Intersects(Sphere3F {Vector3F {1e12F, 2, 3}, 1.0F}));
        CHECK(frustum->Intersects(AABB3F {Vector3F {1e12F, 1, 2}, Vector3F {2e12F, 3, 4}}));
    }

    constexpr auto depth      = ClipDepthRange::OneToZero;
    auto           projection = Perspective(1.0F, 1.5F, 0.5F, infinity, Handedness::Right, depth);
    for (const float invalidConstant: {0.0F, -1.0F, infinity, std::numeric_limits<float>::quiet_NaN()})
    {
        projection(2, 3) = invalidConstant;
        CHECK_FALSE(TryExtractFrustum(projection, depth));
    }
    projection(2, 3) = 0.5F;
    projection(0, 0) = infinity;
    CHECK_FALSE(TryExtractFrustum(projection, depth));

    // Squaring the unnormalized far normal would underflow for this finite range.
    const auto distant = Perspective(1.0F, 1.5F, 0.5F, 1e30F, Handedness::Right, depth);
    const auto frustum = TryExtractFrustum(distant, depth);
    REQUIRE(frustum.has_value());
    CHECK(frustum->HasFarPlane());
    CHECK(frustum->Contains(Vector3F {0, 0, -9e29F}));
    CHECK_FALSE(frustum->Contains(Vector3F {0, 0, -1.1e30F}));
    CHECK_FALSE(TryExtractFrustum(distant, depth, 1e-6F));
}

TEST_CASE("Math camera-relative bounds preserve reflected and sheared geometry", "[Math][Geometry][Frustum]")
{
    constexpr auto  depth    = ClipDepthRange::OneToZero;
    constexpr float infinity = std::numeric_limits<float>::infinity();
    const Matrix4F  finite   = Perspective(1.2F, 1.5F, 0.5F, 64.0F, Handedness::Right, depth);
    const Matrix4F  infinite = Perspective(1.2F, 1.5F, 0.5F, infinity, Handedness::Right, depth);
    const Matrix4F  ortho    = Orthographic(-8.0F, 8.0F, -6.0F, 6.0F, 0.5F, 64.0F, Handedness::Right, depth);
    const Vector3D  origin {1e12, -1e12, 1e12};
    const Vector3D  offset {0.125, -0.5, -12.0};
    const Matrix3D  linear {-2, 0.75, 0, 0, 1, -0.25, 0, 0, 0.5};
    const auto      local = RelativeToOrigin<float>(AffineMatrix3D {linear, origin + offset}, origin);
    const AABB3F    mesh {Vector3F {-1, -2, -1}, Vector3F {3, 1, 2}};
    const AABB3F    bounds = TransformBounds(local, mesh);
    CHECK(TransformBounds(local, AABB3F {}).IsEmpty());
    CHECK(local.Translation() == Vector3F {offset});
    CHECK(local.Linear() == Matrix3F {linear});

    AABB3F reference;
    for (const float x: {mesh.Minimum().X(), mesh.Maximum().X()})
        for (const float y: {mesh.Minimum().Y(), mesh.Maximum().Y()})
            for (const float z: {mesh.Minimum().Z(), mesh.Maximum().Z()})
                reference.Expand(TransformPoint(local, Vector3F {x, y, z}));
    CHECK(bounds == reference);
    for (const auto& projection: {finite, infinite, ortho})
    {
        const auto frustum = TryExtractFrustum(projection, depth);
        REQUIRE(frustum.has_value());
        CHECK(frustum->Intersects(bounds));
        CHECK_FALSE(frustum->Contains(Vector3F {0, 0, -0.25F}));
        CHECK((*frustum)[FrustumPlane::Near].Normal().Z() == Catch::Approx(-1.0));
        CHECK(frustum->HasFarPlane() == (projection != infinite));
        if (frustum->HasFarPlane())
            CHECK((*frustum)[FrustumPlane::Far].Normal().Z() == Catch::Approx(1.0));
        CHECK(frustum->Contains(Vector3F {0, 0, -65}) == (projection == infinite));
    }
}
