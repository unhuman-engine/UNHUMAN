#include "uhepch.h"
#include "UHE/Physics/UrdfImport.h"
#include <Jolt/Jolt.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/quaternion.hpp>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include "UHE/AssetsManager/AssetImport.h"
#include "UHE/AssetsManager/MeshFile.h"
#include "UHE/AssetsManager/PrimitiveGltf.h"
#include "UHE/Core/Xml.h"
#include "UHE/Physics/ZUp.h"
#include "UHE/Renderer/Renderer.h"

namespace UHE::Physics
{
namespace
{
/// A rigid transform in URDF space, kept in doubles until it reaches the engine.
struct Pose
{
    glm::dvec3 Position{0.0};
    glm::dquat Rotation{1.0, 0.0, 0.0, 0.0};
};

Pose operator*(const Pose& a, const Pose& b)
{
    return {a.Position + a.Rotation * b.Position, a.Rotation * b.Rotation};
}

Pose Inverse(const Pose& pose)
{
    const glm::dquat inverse = glm::conjugate(pose.Rotation);
    return {inverse * -pose.Position, inverse};
}

enum class GeometryType
{
    Box,
    Sphere,
    Cylinder,
    Mesh,
};

struct ShapeGeometry
{
    GeometryType Type = GeometryType::Box;
    glm::dvec3 Size{0.0};  ///< box: full lengths along x, y and z
    double Radius = 0.0;   ///< sphere and cylinder
    double Length = 0.0;   ///< cylinder, along z
    std::string Filename;  ///< mesh: a package://, file:// or relative path, as the URDF gives it
    glm::dvec3 Scale{1.0}; ///< mesh
    u32 Line = 0;          ///< mesh: of the <mesh> element, for what goes wrong with its file
};

/// A `<visual>` or a `<collision>`.
struct Shape
{
    std::string Name;
    Pose Origin;
    ShapeGeometry Geometry;
    std::array<float, 4> Color{0.7f, 0.7f, 0.7f, 1.0f}; ///< visuals only
};

struct Inertial
{
    Pose Origin;
    double Mass = 0.0;
    glm::dmat3 Tensor{0.0}; ///< about the centre of mass, in the inertial frame
};

enum class JointType
{
    Fixed,
    Revolute,
    Continuous,
    Prismatic,
    Floating,
    Planar,
};

struct Joint
{
    std::string Name;
    JointType Type = JointType::Fixed;
    int Parent = -1; ///< link index
    int Child = -1;
    Pose Origin;
    glm::dvec3 Axis{1.0, 0.0, 0.0};
    double Lower = 0.0;
    double Upper = 0.0;
    std::optional<double> Effort;
    double Friction = 0.0;
};

struct Link
{
    std::string Name;
    std::optional<Inertial> Inertia;
    std::vector<Shape> Visuals;
    std::vector<Shape> Collisions;
    int ParentJoint = -1;
    std::vector<int> ChildJoints;
};

struct Robot
{
    std::string Name;
    std::vector<Link> Links;
    std::vector<Joint> Joints;
    int Root = -1;
    std::vector<int> Order; ///< links, every parent before its children
};

bool Fail(std::string& error, u32 line, const std::string& message)
{
    error = "line " + std::to_string(line) + ": " + message;
    return false;
}

bool Fail(std::string& error, const Xml::Element& at, const std::string& message)
{
    return Fail(error, at.Line, message);
}

/// Exactly out.size() finite numbers separated by whitespace, in C locale whatever the process uses.
bool ParseNumbers(std::string_view text, std::span<double> out)
{
    const char* at = text.data();
    const char* end = at + text.size();
    for (double& value : out)
    {
        while (at != end && Xml::IsSpace(*at))
            ++at;
        if (at != end && *at == '+')
            ++at;
        const auto [next, status] = std::from_chars(at, end, value);
        if (status != std::errc() || !std::isfinite(value))
            return false;
        at = next;
    }
    while (at != end && Xml::IsSpace(*at))
        ++at;
    return at == end;
}

/// Reads \p attribute into \p out, which keeps its value when the attribute is absent and \p required is false.
bool ReadNumbers(const Xml::Element& element, const char* attribute, std::span<double> out, bool required,
                 std::string& error)
{
    const std::string* text = element.FindAttribute(attribute);
    if (text == nullptr)
        return !required || Fail(error, element, "<" + element.Name + "> needs '" + attribute + "'");
    if (!ParseNumbers(*text, out))
        return Fail(error, element,
                    "<" + element.Name + "> " + attribute + "=\"" + *text + "\" is not " +
                        (out.size() == 1 ? std::string("a number") : std::to_string(out.size()) + " numbers"));
    return true;
}

bool ReadNumber(const Xml::Element& element, const char* attribute, double& out, bool required, std::string& error)
{
    return ReadNumbers(element, attribute, std::span<double>(&out, 1), required, error);
}

bool ReadVector(const Xml::Element& element, const char* attribute, glm::dvec3& out, bool required, std::string& error)
{
    std::array<double, 3> values{out.x, out.y, out.z};
    if (!ReadNumbers(element, attribute, values, required, error))
        return false;
    out = {values[0], values[1], values[2]};
    return true;
}

bool ReadPositive(const Xml::Element& element, const char* attribute, double& out, std::string& error)
{
    if (!ReadNumber(element, attribute, out, true, error))
        return false;
    return out > 0.0 || Fail(error, element, "<" + element.Name + "> " + attribute + " must be positive");
}

const std::string* ReadName(const Xml::Element& element, std::string& error)
{
    const std::string* name = element.FindAttribute("name");
    if (name != nullptr && !name->empty())
        return name;
    Fail(error, element, "<" + element.Name + "> has no name");
    return nullptr;
}

/// The optional `<origin xyz rpy>` child: rpy turns about the fixed x, then y, then z axes.
bool ReadOrigin(const Xml::Element& parent, Pose& pose, std::string& error)
{
    const Xml::Element* origin = parent.FindChild("origin");
    if (origin == nullptr)
        return true;
    glm::dvec3 rpy(0.0);
    if (!ReadVector(*origin, "xyz", pose.Position, false, error) || !ReadVector(*origin, "rpy", rpy, false, error))
        return false;
    pose.Rotation = glm::angleAxis(rpy.z, glm::dvec3(0.0, 0.0, 1.0)) *
                    glm::angleAxis(rpy.y, glm::dvec3(0.0, 1.0, 0.0)) * glm::angleAxis(rpy.x, glm::dvec3(1.0, 0.0, 0.0));
    return true;
}

bool ReadGeometry(const Xml::Element& shape, ShapeGeometry& geometry, std::string& error)
{
    const Xml::Element* element = shape.FindChild("geometry");
    if (element == nullptr)
        return Fail(error, shape, "<" + shape.Name + "> has no <geometry>");
    for (const Xml::Element& child : element->Children)
    {
        if (child.Name == "box")
        {
            geometry.Type = GeometryType::Box;
            if (!ReadVector(child, "size", geometry.Size, true, error))
                return false;
            return (geometry.Size.x > 0.0 && geometry.Size.y > 0.0 && geometry.Size.z > 0.0) ||
                   Fail(error, child, "<box> size must be positive");
        }
        if (child.Name == "sphere")
        {
            geometry.Type = GeometryType::Sphere;
            return ReadPositive(child, "radius", geometry.Radius, error);
        }
        if (child.Name == "cylinder")
        {
            geometry.Type = GeometryType::Cylinder;
            return ReadPositive(child, "radius", geometry.Radius, error) &&
                   ReadPositive(child, "length", geometry.Length, error);
        }
        if (child.Name == "mesh")
        {
            geometry.Type = GeometryType::Mesh;
            geometry.Line = child.Line;
            const std::string* filename = child.FindAttribute("filename");
            if (filename == nullptr || filename->empty())
                return Fail(error, child, "<mesh> needs a filename");
            geometry.Filename = *filename;
            if (!ReadVector(child, "scale", geometry.Scale, false, error))
                return false;
            return (geometry.Scale.x != 0.0 && geometry.Scale.y != 0.0 && geometry.Scale.z != 0.0) ||
                   Fail(error, child, "<mesh> scale must not be zero");
        }
    }
    return Fail(error, *element, "<geometry> holds no box, sphere, cylinder or mesh");
}

bool ReadColor(const Xml::Element& material, std::optional<std::array<float, 4>>& color, std::string& error)
{
    const Xml::Element* element = material.FindChild("color");
    if (element == nullptr)
        return true;
    std::array<double, 4> rgba{};
    if (!ReadNumbers(*element, "rgba", rgba, true, error))
        return false;
    color = std::array<float, 4>{static_cast<float>(rgba[0]), static_cast<float>(rgba[1]), static_cast<float>(rgba[2]),
                                 static_cast<float>(rgba[3])};
    return true;
}

bool ReadShape(const Xml::Element& element, const std::map<std::string, std::array<float, 4>>& materials, Shape& shape,
               std::string& error)
{
    if (const std::string* name = element.FindAttribute("name"))
        shape.Name = *name;
    if (!ReadOrigin(element, shape.Origin, error) || !ReadGeometry(element, shape.Geometry, error))
        return false;
    if (const Xml::Element* material = element.FindChild("material"))
    {
        std::optional<std::array<float, 4>> color;
        if (!ReadColor(*material, color, error))
            return false;
        const std::string* name = material->FindAttribute("name");
        if (color)
            shape.Color = *color;
        else if (name != nullptr && materials.contains(*name))
            shape.Color = materials.at(*name);
    }
    return true;
}

bool ReadInertial(const Xml::Element& element, Inertial& inertial, std::string& error)
{
    if (!ReadOrigin(element, inertial.Origin, error))
        return false;
    if (const Xml::Element* mass = element.FindChild("mass"))
    {
        if (!ReadNumber(*mass, "value", inertial.Mass, true, error))
            return false;
        if (inertial.Mass < 0.0)
            return Fail(error, *mass, "<mass> must not be negative");
    }
    if (const Xml::Element* inertia = element.FindChild("inertia"))
    {
        double ixx = 0.0, ixy = 0.0, ixz = 0.0, iyy = 0.0, iyz = 0.0, izz = 0.0;
        if (!ReadNumber(*inertia, "ixx", ixx, false, error) || !ReadNumber(*inertia, "ixy", ixy, false, error) ||
            !ReadNumber(*inertia, "ixz", ixz, false, error) || !ReadNumber(*inertia, "iyy", iyy, false, error) ||
            !ReadNumber(*inertia, "iyz", iyz, false, error) || !ReadNumber(*inertia, "izz", izz, false, error))
            return false;
        inertial.Tensor = glm::dmat3(ixx, ixy, ixz, ixy, iyy, iyz, ixz, iyz, izz);
    }
    return true;
}

bool ReadLink(const Xml::Element& element, const std::map<std::string, std::array<float, 4>>& materials, Link& link,
              std::string& error)
{
    const std::string* name = ReadName(element, error);
    if (name == nullptr)
        return false;
    link.Name = *name;
    for (const Xml::Element& child : element.Children)
    {
        if (child.Name == "inertial")
        {
            Inertial inertial;
            if (!ReadInertial(child, inertial, error))
                return false;
            link.Inertia = inertial;
        }
        else if (child.Name == "visual" || child.Name == "collision")
        {
            Shape shape;
            if (!ReadShape(child, materials, shape, error))
                return false;
            (child.Name == "visual" ? link.Visuals : link.Collisions).push_back(std::move(shape));
        }
    }
    return true;
}

bool ReadJointType(const Xml::Element& element, JointType& type, std::string& error)
{
    const std::string* text = element.FindAttribute("type");
    if (text == nullptr)
        return Fail(error, element, "<joint> needs a type");
    static constexpr std::array<std::pair<std::string_view, JointType>, 6> kTypes = {{
        {"fixed", JointType::Fixed},
        {"revolute", JointType::Revolute},
        {"continuous", JointType::Continuous},
        {"prismatic", JointType::Prismatic},
        {"floating", JointType::Floating},
        {"planar", JointType::Planar},
    }};
    for (const auto& [name, value] : kTypes)
        if (*text == name)
        {
            type = value;
            return true;
        }
    return Fail(error, element, "unknown joint type '" + *text + "'");
}

/// The link a `<parent>` or `<child>` element names.
bool ReadJointLink(const Xml::Element& joint, const std::string& name, const char* role,
                   const std::unordered_map<std::string, int>& links, int& link, std::string& error)
{
    const Xml::Element* element = joint.FindChild(role);
    const std::string* linkName = element != nullptr ? element->FindAttribute("link") : nullptr;
    if (linkName == nullptr)
        return Fail(error, joint, "joint '" + name + "' has no <" + role + " link=\"...\">");
    const auto found = links.find(*linkName);
    if (found == links.end())
        return Fail(error, *element, "joint '" + name + "' names link '" + *linkName + "', which does not exist");
    link = found->second;
    return true;
}

bool ReadJoint(const Xml::Element& element, const std::unordered_map<std::string, int>& links, Joint& joint,
               std::string& error)
{
    const std::string* name = ReadName(element, error);
    if (name == nullptr)
        return false;
    joint.Name = *name;
    if (!ReadJointType(element, joint.Type, error) ||
        !ReadJointLink(element, joint.Name, "parent", links, joint.Parent, error) ||
        !ReadJointLink(element, joint.Name, "child", links, joint.Child, error) ||
        !ReadOrigin(element, joint.Origin, error))
        return false;
    if (const Xml::Element* axis = element.FindChild("axis"))
    {
        if (!ReadVector(*axis, "xyz", joint.Axis, true, error))
            return false;
        if (glm::length(joint.Axis) < 1e-9)
            return Fail(error, *axis, "joint '" + joint.Name + "' has a zero axis");
        joint.Axis = glm::normalize(joint.Axis);
    }
    const Xml::Element* limit = element.FindChild("limit");
    if (limit != nullptr)
    {
        double effort = 0.0;
        if (!ReadNumber(*limit, "lower", joint.Lower, false, error) ||
            !ReadNumber(*limit, "upper", joint.Upper, false, error) ||
            !ReadNumber(*limit, "effort", effort, false, error))
            return false;
        if (limit->FindAttribute("effort") != nullptr)
            joint.Effort = effort;
        if (joint.Lower > joint.Upper)
            return Fail(error, *limit, "joint '" + joint.Name + "' has its lower limit above its upper one");
    }
    else if (joint.Type == JointType::Revolute || joint.Type == JointType::Prismatic)
    {
        return Fail(error, element, "joint '" + joint.Name + "' needs a <limit>");
    }
    if (const Xml::Element* dynamics = element.FindChild("dynamics"))
        if (!ReadNumber(*dynamics, "friction", joint.Friction, false, error))
            return false;
    return true;
}

/// Links, joints and the tree they form; every way the tree can be broken is an error.
bool ReadRobot(const Xml::Element& root, Robot& robot, std::string& error)
{
    if (root.Name != "robot")
        return Fail(error, root, "the root element is <" + root.Name + ">, not <robot>");
    const std::string* name = ReadName(root, error);
    if (name == nullptr)
        return false;
    robot.Name = *name;

    // Named materials can be used before the place they are defined.
    std::map<std::string, std::array<float, 4>> materials;
    for (const Xml::Element& child : root.Children)
    {
        const std::string* materialName = child.Name == "material" ? child.FindAttribute("name") : nullptr;
        std::optional<std::array<float, 4>> color;
        if (materialName != nullptr && !ReadColor(child, color, error))
            return false;
        if (color)
            materials[*materialName] = *color;
    }

    std::unordered_map<std::string, int> linkIndex;
    for (const Xml::Element& child : root.Children)
    {
        if (child.Name != "link")
            continue;
        Link link;
        if (!ReadLink(child, materials, link, error))
            return false;
        if (!linkIndex.emplace(link.Name, static_cast<int>(robot.Links.size())).second)
            return Fail(error, child, "two links are named '" + link.Name + "'");
        robot.Links.push_back(std::move(link));
    }
    if (robot.Links.empty())
        return Fail(error, root, "the robot has no links");

    for (const Xml::Element& child : root.Children)
    {
        if (child.Name != "joint")
            continue;
        Joint joint;
        if (!ReadJoint(child, linkIndex, joint, error))
            return false;
        const int index = static_cast<int>(robot.Joints.size());
        Link& childLink = robot.Links[static_cast<size_t>(joint.Child)];
        if (joint.Parent == joint.Child)
            return Fail(error, child, "joint '" + joint.Name + "' joins link '" + childLink.Name + "' to itself");
        if (childLink.ParentJoint >= 0)
            return Fail(error, child,
                        "link '" + childLink.Name + "' is the child of two joints, '" +
                            robot.Joints[static_cast<size_t>(childLink.ParentJoint)].Name + "' and '" + joint.Name +
                            "'");
        childLink.ParentJoint = index;
        robot.Links[static_cast<size_t>(joint.Parent)].ChildJoints.push_back(index);
        robot.Joints.push_back(std::move(joint));
    }

    for (size_t i = 0; i < robot.Links.size(); ++i)
    {
        if (robot.Links[i].ParentJoint >= 0)
            continue;
        if (robot.Root >= 0)
            return Fail(error, root,
                        "the robot has two roots, links '" + robot.Links[static_cast<size_t>(robot.Root)].Name +
                            "' and '" + robot.Links[i].Name + "': every link but one must be a joint's child");
        robot.Root = static_cast<int>(i);
    }
    if (robot.Root < 0)
        return Fail(error, root, "the joints form a cycle: every link is a joint's child, so none is the root");

    // With one parent per link and one root, a link the root cannot reach is on a cycle.
    std::vector<int> pending{robot.Root};
    while (!pending.empty())
    {
        const int link = pending.back();
        pending.pop_back();
        robot.Order.push_back(link);
        for (const int joint : robot.Links[static_cast<size_t>(link)].ChildJoints)
            pending.push_back(robot.Joints[static_cast<size_t>(joint)].Child);
    }
    if (robot.Order.size() != robot.Links.size())
    {
        std::vector<bool> reached(robot.Links.size(), false);
        for (const int link : robot.Order)
            reached[static_cast<size_t>(link)] = true;
        const auto cut = std::ranges::find(reached, false);
        return Fail(error, root,
                    "the joints form a cycle through link '" +
                        robot.Links[static_cast<size_t>(cut - reached.begin())].Name + "'");
    }
    return true;
}

/// A link that collides or has mass gets a body; one with neither is only a frame, carried by its parent's body.
enum class LinkKind
{
    Frame,
    Static,
    Dynamic,
};

/// Letters, digits, '-' and '_' only: names come from the file and become file names.
std::string FileStem(std::string_view name)
{
    std::string stem;
    for (const char c : name)
    {
        const bool keep =
            (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        stem += keep ? c : '_';
    }
    return stem.empty() ? std::string("unnamed") : stem;
}

/**
 * Euler angles as TransformComponent reads them: glm::quat(angles) turns about
 * X, then Y, then Z. Taken in double, because glm::eulerAngles in float loses
 * up to a degree near a pitch of +-90 degrees, which every yawed camera
 * optical frame (rpy "-1.5708 0 -1.5708") has.
 */
glm::vec3 EulerAngles(const glm::dquat& rotation)
{
    const glm::dmat3 r = glm::mat3_cast(glm::normalize(rotation)); // r[column][row]
    if (std::abs(r[0][2]) > 1.0 - 1e-9)
    {
        // At +-90 degrees of pitch, roll and yaw turn about the same axis: all of it goes to the roll.
        return glm::vec3(
            glm::dvec3(std::atan2(-r[2][1], r[1][1]), std::copysign(glm::half_pi<double>(), -r[0][2]), 0.0));
    }
    return glm::vec3(glm::dvec3(std::atan2(r[1][2], r[2][2]), std::asin(-r[0][2]), std::atan2(r[0][1], r[0][0])));
}

void SetLocalPose(Entity entity, const glm::vec3& position, const glm::dquat& rotation)
{
    auto& transform = entity.GetComponent<TransformComponent>();
    transform.Translation = position;
    transform.Rotation = EulerAngles(rotation);
}

/// A link's mesh collision, written in the link's space with its origin and scale applied.
struct CollisionFile
{
    std::filesystem::path Path;
    glm::vec3 HullCentre{0.0f}; ///< of a link with mass, where Jolt puts the centre of mass of its hull
};

/// The collider of \p shape, in its link's space; returns the shape's centre there.
glm::vec3 AddCollider(Entity entity, const Shape& shape, const CollisionFile& mesh, bool dynamic,
                      const UrdfImportOptions& options)
{
    const glm::vec3 offset(ZUpToEngine(shape.Origin.Position));
    const glm::vec3 rotation = EulerAngles(ZUpToEngine(shape.Origin.Rotation));
    // URDF gives no friction; MuJoCo's default of 1 keeps the two backends alike (Jolt's own is 0.2).
    constexpr float kFriction = 1.0f;
    const ShapeGeometry& geometry = shape.Geometry;
    switch (geometry.Type)
    {
        case GeometryType::Box:
        {
            auto& box = entity.AddComponent<BoxCollider3DComponent>();
            box.Offset = offset;
            box.Rotation = rotation;
            box.HalfExtent = glm::abs(glm::vec3(ZUpToEngine(geometry.Size * 0.5)));
            box.Friction = kFriction;
            break;
        }
        case GeometryType::Sphere:
        {
            auto& sphere = entity.AddComponent<SphereCollider3DComponent>();
            sphere.Offset = offset;
            sphere.Rotation = rotation;
            sphere.Radius = static_cast<float>(geometry.Radius);
            sphere.Friction = kFriction;
            break;
        }
        case GeometryType::Cylinder:
        {
            // Along URDF z, which is the engine's Y, the cylinder collider's own axis.
            auto& cylinder = entity.AddComponent<CylinderCollider3DComponent>();
            cylinder.Offset = offset;
            cylinder.Rotation = rotation;
            cylinder.Radius = static_cast<float>(geometry.Radius);
            cylinder.HalfHeight = static_cast<float>(geometry.Length * 0.5);
            cylinder.Friction = kFriction;
            break;
        }
        case GeometryType::Mesh:
        {
            // Jolt collides with triangles only on a body that does not move; a dynamic one gets their hull.
            auto& collider = entity.AddComponent<MeshCollider3DComponent>();
            collider.ModelPath = MakeAssetRelativePath(mesh.Path, options.AssetRoot);
            collider.Convex = dynamic;
            collider.Friction = kFriction;
            return mesh.HullCentre;
        }
    }
    return offset;
}

void SetMassProperties(RigidBody3DComponent& body, const Inertial& inertial, const glm::vec3& shapeCentre,
                       const Robot& robot, const Link& link)
{
    body.Mass = static_cast<float>(inertial.Mass);
    // Jolt moves the centre of mass away from the collider's own centre, URDF places it in the link frame.
    body.CenterOfMassOffset = glm::vec3(ZUpToEngine(inertial.Origin.Position)) - shapeCentre;

    // Into the link frame, then into engine axes: both are rotations R, taking I to R I R^T.
    const glm::dmat3 frame = glm::mat3_cast(inertial.Origin.Rotation);
    const glm::dmat3 axes(ZUpToEngine(glm::dvec3(1.0, 0.0, 0.0)), ZUpToEngine(glm::dvec3(0.0, 1.0, 0.0)),
                          ZUpToEngine(glm::dvec3(0.0, 0.0, 1.0)));
    const glm::dmat3 turn = axes * frame;
    const glm::dmat3 tensor = turn * inertial.Tensor * glm::transpose(turn);
    const glm::dvec3 moments(tensor[0][0], tensor[1][1], tensor[2][2]);
    if (moments.x <= 0.0 || moments.y <= 0.0 || moments.z <= 0.0)
    {
        UHE_CORE_WARN("URDF '{0}': link '{1}' has an inertia that is not positive; Jolt computes one from its "
                      "collider and mass",
                      robot.Name, link.Name);
        return;
    }
    // The override holds principal moments along the body's axes, so products of inertia are lost.
    const double products = std::max({std::abs(tensor[1][0]), std::abs(tensor[2][0]), std::abs(tensor[2][1])});
    if (products > 0.01 * std::max({moments.x, moments.y, moments.z}))
        UHE_CORE_WARN("URDF '{0}': link '{1}' has an inertia that is not diagonal in its frame; only the diagonal "
                      "is kept",
                      robot.Name, link.Name);
    body.OverrideInertia = true;
    body.Inertia = glm::vec3(moments);
}

/// Limits the encoder can hold: it reads 0 at the start pose, and a hinge's lie in [-pi, pi].
void SetLimits(Joint3DComponent& component, const Joint& joint, const Robot& robot)
{
    const bool hinge = component.Type == Joint3DComponent::JointType::Hinge;
    const double lowest = hinge ? -glm::pi<double>() : -std::numeric_limits<double>::infinity();
    const double highest = hinge ? glm::pi<double>() : std::numeric_limits<double>::infinity();
    const double lower = std::clamp(joint.Lower, lowest, 0.0);
    const double upper = std::clamp(joint.Upper, 0.0, highest);
    if (lower != joint.Lower || upper != joint.Upper)
    {
        const bool aroundStart = joint.Lower > 0.0 || joint.Upper < 0.0;
        const bool pastHalfTurn = joint.Lower < lowest || joint.Upper > highest;
        const char* reason = aroundStart && pastHalfTurn
                                 ? "they must hold the start pose and a hinge's lie in [-pi, pi]"
                             : aroundStart ? "they must hold the start pose, where the encoder reads 0"
                                           : "a hinge's lie in [-pi, pi]";
        UHE_CORE_WARN("URDF '{0}': joint '{1}' limits [{2}, {3}] become [{4}, {5}]: {6}", robot.Name, joint.Name,
                      joint.Lower, joint.Upper, lower, upper, reason);
    }
    component.LimitsEnabled = true;
    component.LimitMin = static_cast<float>(lower);
    component.LimitMax = static_cast<float>(upper);
}

void AddJoint(Entity entity, const Joint& joint, u64 connected, const Robot& robot)
{
    auto& component = entity.AddComponent<Joint3DComponent>();
    component.ConnectedEntity = connected;
    // The joint frame is the child's frame: the anchor is its origin and the axis is in its space.
    component.Anchor = glm::vec3(0.0f);
    component.Axis = glm::vec3(ZUpToEngine(joint.Axis));
    component.Friction = static_cast<float>(joint.Friction);
    if (joint.Effort)
        component.MotorMaxForce = static_cast<float>(*joint.Effort);
    switch (joint.Type)
    {
        case JointType::Revolute:
            component.Type = Joint3DComponent::JointType::Hinge;
            SetLimits(component, joint, robot);
            break;
        case JointType::Continuous:
            component.Type = Joint3DComponent::JointType::Hinge;
            break;
        case JointType::Prismatic:
            component.Type = Joint3DComponent::JointType::Slider;
            SetLimits(component, joint, robot);
            break;
        case JointType::Planar:
            component.Type = Joint3DComponent::JointType::Planar;
            break;
        default: // fixed: a floating joint is never built
            component.Type = Joint3DComponent::JointType::Fixed;
            break;
    }
}

enum class MeshFormat
{
    Stl,
    Obj,
    Gltf, ///< .gltf and .glb
    Collada,
    Other,
};

MeshFormat FormatOf(const ShapeGeometry& mesh)
{
    std::string extension = std::filesystem::path(mesh.Filename).extension().string();
    for (char& c : extension)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (extension == ".stl")
        return MeshFormat::Stl;
    if (extension == ".obj")
        return MeshFormat::Obj;
    if (extension == ".gltf" || extension == ".glb")
        return MeshFormat::Gltf;
    return extension == ".dae" ? MeshFormat::Collada : MeshFormat::Other;
}

/// Whether the importer reads \p shape's mesh; a warning names the file when it does not.
bool IsReadable(const Robot& robot, const Link& link, const Shape& shape)
{
    const MeshFormat format = FormatOf(shape.Geometry);
    const std::string file = std::filesystem::path(shape.Geometry.Filename).filename().string();
    if (format == MeshFormat::Collada)
        UHE_CORE_WARN("URDF '{0}': link '{1}' has a COLLADA mesh '{2}', which is not imported; convert it to glTF, "
                      "STL or OBJ",
                      robot.Name, link.Name, file);
    else if (format == MeshFormat::Other)
        UHE_CORE_WARN("URDF '{0}': link '{1}' has a mesh '{2}' in a format that is not imported; glTF, STL and OBJ "
                      "are",
                      robot.Name, link.Name, file);
    return format != MeshFormat::Collada && format != MeshFormat::Other;
}

/// Each link's collider: the first of its collisions the importer can build, since an entity has one collider.
std::vector<const Shape*> ChooseColliders(const Robot& robot, const UrdfImportOptions& options)
{
    std::vector<const Shape*> colliders(robot.Links.size(), nullptr);
    for (size_t i = 0; i < robot.Links.size(); ++i)
    {
        const Link& link = robot.Links[i];
        for (const Shape& shape : link.Collisions)
        {
            if (shape.Geometry.Type == GeometryType::Mesh)
            {
                if (options.ModelFolder.empty())
                {
                    UHE_CORE_WARN("URDF '{0}': link '{1}' has a mesh collision, which is not imported with no model "
                                  "folder to write it to",
                                  robot.Name, link.Name);
                    continue;
                }
                if (!IsReadable(robot, link, shape))
                    continue;
            }
            if (colliders[i] != nullptr)
                UHE_CORE_WARN("URDF '{0}': link '{1}' has more than one collision; an entity has one collider, so "
                              "only the first is imported",
                              robot.Name, link.Name);
            else
                colliders[i] = &shape;
        }
    }
    return colliders;
}

/// The folder of ROS package \p name: the first of that name from the absolute \p folder up, as one of those
/// folders or a child of one, then the same for each entry of ROS_PACKAGE_PATH.
std::optional<std::filesystem::path> FindPackage(const std::string& name, const std::filesystem::path& folder)
{
    std::error_code ec;
    const auto packageAt = [&](const std::filesystem::path& dir) -> std::optional<std::filesystem::path>
    {
        if (dir.filename() == name)
            return dir;
        if (std::filesystem::is_directory(dir / name, ec))
            return dir / name;
        return std::nullopt;
    };
    for (std::filesystem::path dir = folder;; dir = dir.parent_path())
    {
        if (std::optional<std::filesystem::path> found = packageAt(dir))
            return found;
        if (dir == dir.parent_path())
            break;
    }

    constexpr char kListSeparator = std::filesystem::path::preferred_separator == '\\' ? ';' : ':';
    const char* list = std::getenv("ROS_PACKAGE_PATH");
    for (std::string_view rest = list != nullptr ? list : ""; !rest.empty();)
    {
        const size_t end = std::min(rest.find(kListSeparator), rest.size());
        std::filesystem::path entry(rest.substr(0, end));
        rest.remove_prefix(std::min(end + 1, rest.size()));
        if (!entry.has_filename())
            entry = entry.parent_path(); // "path/to/src/"
        if (entry.empty() || !std::filesystem::is_directory(entry, ec))
            continue;
        if (std::optional<std::filesystem::path> found = packageAt(entry))
            return found;
    }
    return std::nullopt;
}

/// The file a <mesh> names: package://<package>/<path>, file://<path>, or a path relative to the URDF's folder.
bool ResolveMesh(const ShapeGeometry& mesh, const std::filesystem::path& folder, std::filesystem::path& path,
                 std::string& error)
{
    constexpr std::string_view kPackage = "package://";
    constexpr std::string_view kFile = "file://";
    const std::string_view name = mesh.Filename;
    if (name.starts_with(kPackage))
    {
        const std::string_view rest = name.substr(kPackage.size());
        const size_t slash = rest.find('/');
        if (slash == 0 || slash == std::string_view::npos || slash + 1 == rest.size())
            return Fail(error, mesh.Line, "mesh '" + mesh.Filename + "' names no file in a package");
        const std::string package(rest.substr(0, slash));
        const std::optional<std::filesystem::path> root = FindPackage(package, folder);
        if (!root)
            return Fail(error, mesh.Line,
                        "the package of mesh '" + mesh.Filename +
                            "' is not found: no folder above the URDF is named '" + package +
                            "' or holds one, and neither does an entry of ROS_PACKAGE_PATH");
        path = *root / rest.substr(slash + 1);
    }
    else if (name.starts_with(kFile))
    {
        std::string_view rest = name.substr(kFile.size());
        // file:///C:/... has a slash before the drive.
        if (rest.size() > 2 && rest[0] == '/' && rest[2] == ':')
            rest.remove_prefix(1);
        path = folder / rest;
    }
    else
    {
        path = folder / name;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec) ||
           Fail(error, mesh.Line, "mesh '" + mesh.Filename + "' is not found at '" + path.string() + "'");
}

/// Reads all of \p path, its size checked first: the file is untrusted and could be any size.
bool ReadFile(const std::filesystem::path& path, size_t maxBytes, std::string& text, std::string& error)
{
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec)
    {
        error = "cannot read '" + path.string() + "': " + ec.message();
        return false;
    }
    if (size > maxBytes)
    {
        error = std::to_string(size) + " bytes; the limit is " + std::to_string(maxBytes);
        return false;
    }
    text.assign(static_cast<size_t>(size), '\0');
    std::ifstream in(path, std::ios::binary);
    in.read(text.data(), static_cast<std::streamsize>(size));
    if (!in)
    {
        error = "cannot read '" + path.string() + "'";
        return false;
    }
    return true;
}

/// The triangles of \p geometry's mesh in engine axes, scaled, then placed by \p place (engine space).
bool LoadMesh(const ShapeGeometry& geometry, const std::filesystem::path& folder, const Pose& place,
              MeshFile::Mesh& mesh, std::string& error)
{
    std::filesystem::path path;
    if (!ResolveMesh(geometry, folder, path, error))
        return false;
    const std::string what = "mesh '" + path.filename().string() + "': ";
    const MeshFormat format = FormatOf(geometry);
    if (format == MeshFormat::Gltf)
    {
        RD3d::Model model;
        RD3d::ModelLoadOptions load;
        load.upload = false;
        if (!model.loadModel(path, load))
            return Fail(error, geometry.Line, what + "the glTF does not load");
        mesh = {};
        for (const RD3d::Mesh& node : model.GetMesh())
        {
            // Placed as a mesh collider places it: a skinned mesh sits at the model's origin.
            const glm::mat4 local = node.skinIndex >= 0 ? glm::mat4(1.0f) : node.LocalTransform;
            for (const RD3d::Primitive& primitive : model.GetGeometry()[node.geometryIndex].primitive)
            {
                const auto first = static_cast<u32>(mesh.Positions.size());
                for (const RD3d::Vertex& vertex : primitive.vertices)
                    mesh.Positions.emplace_back(local * glm::vec4(vertex.position, 1.0f));
                for (const u32 index : primitive.indices)
                    mesh.Indices.push_back(first + index);
            }
        }
    }
    else
    {
        const MeshFile::Limits limits;
        std::string bytes;
        std::string message;
        if (!ReadFile(path, limits.MaxBytes, bytes, message) ||
            !(format == MeshFormat::Stl ? MeshFile::ReadStl(bytes, mesh, message, limits)
                                        : MeshFile::ReadObj(bytes, mesh, message, limits)))
            return Fail(error, geometry.Line, what + message);
    }

    // glTF is Y-up like the engine, so only its scale changes axes; STL and OBJ are in the link's Z-up frame.
    const bool zUp = format != MeshFormat::Gltf;
    const glm::dvec3 scale = zUp ? geometry.Scale : ZUpScaleToEngine(geometry.Scale);
    for (glm::vec3& position : mesh.Positions)
    {
        const glm::dvec3 scaled = glm::dvec3(position) * scale;
        position = glm::vec3(place.Rotation * (zUp ? ZUpToEngine(scaled) : scaled) + place.Position);
    }
    // A mirroring scale turns the triangles inside out: their winding turns back.
    if (scale.x * scale.y * scale.z < 0.0)
        for (size_t i = 0; i + 2 < mesh.Indices.size(); i += 3)
            std::swap(mesh.Indices[i + 1], mesh.Indices[i + 2]);
    return true;
}

/// The centre of mass Jolt gives the hull of \p positions, from which a body's CenterOfMassOffset is measured.
glm::vec3 HullCentre(const std::vector<glm::vec3>& positions)
{
    JPH::ConvexHullShapeSettings settings;
    settings.mPoints.reserve(positions.size());
    for (const glm::vec3& p : positions)
        settings.mPoints.emplace_back(p.x, p.y, p.z);
    const JPH::ShapeSettings::ShapeResult hull = settings.Create();
    // A hull Jolt cannot build fails again in Play, which says so: the link gets no body to offset.
    if (hull.HasError())
        return glm::vec3(0.0f);
    const JPH::Vec3 centre = hull.Get()->GetCenterOfMass();
    return {centre.GetX(), centre.GetY(), centre.GetZ()};
}

struct VisualFile
{
    const Shape* Visual = nullptr;
    int Link = -1;
    std::string EntityName;
    std::filesystem::path Path;
    glm::vec3 Scale{1.0f}; ///< the entity's: a unit shape's size, or a glTF mesh's own scale
};

/**
 * Writes the visuals and the mesh collisions before any entity exists, so a
 * file that cannot be read or written leaves the scene untouched. A glTF
 * visual is used as it is; every other one is written as a glTF.
 */
bool WriteModels(const Robot& robot, const std::filesystem::path& urdfFolder, const UrdfImportOptions& options,
                 const std::vector<const Shape*>& colliders, std::vector<VisualFile>& visuals,
                 std::vector<CollisionFile>& collisions, std::string& error)
{
    if (options.ModelFolder.empty())
        return true;
    const std::filesystem::path folder = options.ModelFolder / FileStem(robot.Name);
    std::set<std::string> stems;
    const auto fileFor = [&](const std::string& name)
    {
        std::string stem = FileStem(name);
        for (int n = 2; !stems.insert(stem).second; ++n)
            stem = FileStem(name) + "_" + std::to_string(n);
        return folder / (stem + ".gltf");
    };
    constexpr float kRoughness = 0.6f;
    for (const int index : robot.Order)
    {
        const auto i = static_cast<size_t>(index);
        const Link& link = robot.Links[i];
        for (size_t v = 0; v < link.Visuals.size(); ++v)
        {
            const Shape& visual = link.Visuals[v];
            const ShapeGeometry& geometry = visual.Geometry;
            if (geometry.Type == GeometryType::Mesh && !IsReadable(robot, link, visual))
                continue;
            const std::string suffix = link.Visuals.size() > 1 ? " " + std::to_string(v + 1) : std::string();
            VisualFile& file = visuals.emplace_back();
            file.Visual = &visual;
            file.Link = index;
            file.EntityName = visual.Name.empty() ? link.Name + " visual" + suffix : visual.Name;
            if (geometry.Type == GeometryType::Mesh && FormatOf(geometry) == MeshFormat::Gltf)
            {
                file.Scale = glm::vec3(ZUpScaleToEngine(geometry.Scale));
                if (!ResolveMesh(geometry, urdfFolder, file.Path, error))
                    return false;
                continue;
            }
            file.Path = fileFor(link.Name + suffix);
            bool written = false;
            switch (geometry.Type)
            {
                case GeometryType::Box:
                    file.Scale = glm::vec3(ZUpScaleToEngine(geometry.Size));
                    written = WritePrimitiveGltf(file.Path, PrimitiveShape::Cube, visual.Color, kRoughness, &error);
                    break;
                case GeometryType::Sphere:
                    file.Scale = glm::vec3(static_cast<float>(2.0 * geometry.Radius));
                    written = WritePrimitiveGltf(file.Path, PrimitiveShape::Sphere, visual.Color, kRoughness, &error);
                    break;
                case GeometryType::Cylinder:
                    file.Scale = glm::vec3(2.0 * geometry.Radius, geometry.Length, 2.0 * geometry.Radius);
                    written = WritePrimitiveGltf(file.Path, PrimitiveShape::Cylinder, visual.Color, kRoughness, &error);
                    break;
                case GeometryType::Mesh:
                {
                    MeshFile::Mesh mesh;
                    written = LoadMesh(geometry, urdfFolder, Pose{}, mesh, error) &&
                              WriteMeshGltf(file.Path, mesh.Positions, mesh.Indices, MeshShading::Flat, visual.Color,
                                            kRoughness, &error);
                    break;
                }
            }
            if (!written)
                return false;
        }

        const Shape* collider = colliders[i];
        if (collider == nullptr || collider->Geometry.Type != GeometryType::Mesh)
            continue;
        // In the link's space, since a mesh collider has no offset of its own. Smooth shading keeps the
        // vertices shared, so the triangles of a static link's collider know their neighbours.
        const Pose origin{ZUpToEngine(collider->Origin.Position), ZUpToEngine(collider->Origin.Rotation)};
        CollisionFile& file = collisions[i];
        file.Path = fileFor(link.Name + " collision");
        MeshFile::Mesh mesh;
        if (!LoadMesh(collider->Geometry, urdfFolder, origin, mesh, error) ||
            !WriteMeshGltf(file.Path, mesh.Positions, mesh.Indices, MeshShading::Smooth, collider->Color, kRoughness,
                           &error))
            return false;
        if (link.Inertia && link.Inertia->Mass > 0.0)
            file.HullCentre = HullCentre(mesh.Positions);
    }
    return true;
}

/// A child of the link's entity: a unit shape scaled to size, or a mesh.
void AddVisual(Scene& scene, Entity linkEntity, const VisualFile& file, const UrdfImportOptions& options)
{
    Entity entity = scene.CreateEntity(file.EntityName);
    scene.ReparentEntity(entity, linkEntity);
    SetLocalPose(entity, glm::vec3(ZUpToEngine(file.Visual->Origin.Position)),
                 ZUpToEngine(file.Visual->Origin.Rotation));
    entity.GetComponent<TransformComponent>().Scale = file.Scale;

    auto& model = entity.AddComponent<Model3DComponent>();
    model.ModelPath = MakeAssetRelativePath(file.Path, options.AssetRoot);
    RD3d::ModelLoadOptions load;
    load.upload = Renderer::HasDevice();
    model.IsLoaded = model.ModelData->loadModel(file.Path, load);
}

Entity Build(Scene& scene, const Robot& robot, const UrdfImportOptions& options,
             const std::vector<const Shape*>& colliders, const std::vector<VisualFile>& visuals,
             const std::vector<CollisionFile>& collisions)
{
    const size_t count = robot.Links.size();
    const Link& rootLink = robot.Links[static_cast<size_t>(robot.Root)];
    const bool fixedBase = options.FixedBase || rootLink.Name == "world";

    std::vector<Pose> world(count);
    std::vector<bool> anchored(count, false); // welded to a fixed base through fixed joints only
    std::vector<bool> massive(count, false);
    std::vector<LinkKind> kind(count, LinkKind::Frame);
    std::vector<int> carrier(count, -1); // the link whose body moves this one; -1 is the world or nothing
    for (const int index : robot.Order)
    {
        const auto i = static_cast<size_t>(index);
        const Link& link = robot.Links[i];
        const Joint* joint = link.ParentJoint >= 0 ? &robot.Joints[static_cast<size_t>(link.ParentJoint)] : nullptr;
        if (joint != nullptr)
        {
            const auto parent = static_cast<size_t>(joint->Parent);
            world[i] = world[parent] * joint->Origin;
            anchored[i] = anchored[parent] && joint->Type == JointType::Fixed;
        }
        else
        {
            anchored[i] = fixedBase;
        }

        // A massless link is a frame of reference; URDF often gives one zero mass instead of no <inertial>.
        massive[i] = link.Inertia && link.Inertia->Mass > 0.0;
        if (massive[i])
            kind[i] = LinkKind::Dynamic;
        else if (colliders[i] != nullptr)
            kind[i] = anchored[i] ? LinkKind::Static : LinkKind::Dynamic;

        if (kind[i] != LinkKind::Frame)
            carrier[i] = index;
        else if (joint != nullptr)
            carrier[i] = carrier[static_cast<size_t>(joint->Parent)];
    }

    Entity root = scene.CreateEntity(robot.Name);
    auto& placement = root.GetComponent<TransformComponent>();
    placement.Translation = options.Position;
    placement.Rotation = options.Rotation;
    std::vector<Entity> entities(count);
    for (const int index : robot.Order)
    {
        const auto i = static_cast<size_t>(index);
        const Link& link = robot.Links[i];
        const Joint* joint = link.ParentJoint >= 0 ? &robot.Joints[static_cast<size_t>(link.ParentJoint)] : nullptr;
        Entity entity = scene.CreateEntity(link.Name);
        entities[i] = entity;

        // Links with bodies are siblings under the root; a frame rides on the body that carries it, so it
        // follows that body in Play.
        const int frameOf = kind[i] == LinkKind::Frame ? carrier[i] : -1;
        const Pose local = frameOf >= 0 ? Inverse(world[static_cast<size_t>(frameOf)]) * world[i] : world[i];
        scene.ReparentEntity(entity, frameOf >= 0 ? entities[static_cast<size_t>(frameOf)] : root);
        SetLocalPose(entity, glm::vec3(ZUpToEngine(local.Position)), ZUpToEngine(local.Rotation));

        if (kind[i] == LinkKind::Frame)
        {
            if (joint != nullptr && joint->Type != JointType::Fixed)
                UHE_CORE_WARN("URDF '{0}': link '{1}' has neither mass nor a collision, so joint '{2}' has nothing "
                              "to move; the link stays where it is on its parent",
                              robot.Name, link.Name, joint->Name);
        }
        else
        {
            auto& body = entity.AddComponent<RigidBody3DComponent>();
            body.Type = kind[i] == LinkKind::Static ? RigidBody3DComponent::BodyType::Static
                                                    : RigidBody3DComponent::BodyType::Dynamic;
            // URDF describes no drag on a link; Jolt's default damping would slow every joint.
            body.LinearDamping = 0.0f;
            body.AngularDamping = 0.0f;

            glm::vec3 shapeCentre(0.0f);
            if (colliders[i] != nullptr)
            {
                shapeCentre = AddCollider(entity, *colliders[i], collisions[i], kind[i] == LinkKind::Dynamic, options);
            }
            else
            {
                // Jolt builds no body without a shape: a link with mass and nothing to collide with gets a small
                // sensor sphere, which carries the mass and the joints and touches nothing.
                entity.AddComponent<SphereCollider3DComponent>().Radius = 0.01f;
                body.IsSensor = true;
            }

            if (massive[i])
                SetMassProperties(body, *link.Inertia, shapeCentre, robot, link);
            else if (kind[i] == LinkKind::Dynamic)
                UHE_CORE_WARN("URDF '{0}': link '{1}' collides but has no mass; it is simulated as {2} kg", robot.Name,
                              link.Name, body.Mass);
        }

        if (kind[i] != LinkKind::Dynamic)
            continue;
        if (joint == nullptr)
        {
            if (fixedBase)
                entity.AddComponent<Joint3DComponent>().Type = Joint3DComponent::JointType::Fixed; // to the world
            continue;
        }
        if (joint->Type == JointType::Floating)
            continue;
        const int target = carrier[static_cast<size_t>(joint->Parent)];
        if (target < 0 && !fixedBase)
        {
            // Its parent is a frame on a floating base (base_footprint): nothing to join it to.
            if (joint->Type != JointType::Fixed)
                UHE_CORE_WARN("URDF '{0}': joint '{1}' joins '{2}' to a link with no body; it is not built", robot.Name,
                              joint->Name, link.Name);
            continue;
        }
        AddJoint(entity, *joint, target >= 0 ? static_cast<u64>(entities[static_cast<size_t>(target)].GetUUID()) : 0,
                 robot);
    }

    for (const VisualFile& file : visuals)
        AddVisual(scene, entities[static_cast<size_t>(file.Link)], file, options);
    return root;
}
} // namespace

Entity ImportUrdf(Scene& scene, const std::filesystem::path& urdf, const UrdfImportOptions& options, std::string& error)
{
    const std::string file = urdf.filename().string();
    const Xml::Limits limits;
    std::string text;
    std::string message;
    std::optional<Xml::Element> document;
    if (ReadFile(urdf, limits.MaxBytes, text, message))
        document = Xml::Parse(text, message, limits);
    Robot robot;
    if (!document || !ReadRobot(*document, robot, message))
    {
        error = file + ": " + message;
        return {};
    }

    const std::vector<const Shape*> colliders = ChooseColliders(robot, options);
    std::vector<VisualFile> visuals;
    std::vector<CollisionFile> collisions(robot.Links.size());
    std::error_code ec;
    const std::filesystem::path folder = std::filesystem::absolute(urdf, ec).parent_path();
    if (!WriteModels(robot, folder, options, colliders, visuals, collisions, message))
    {
        error = file + ": " + message;
        return {};
    }
    return Build(scene, robot, options, colliders, visuals, collisions);
}
} // namespace UHE::Physics
