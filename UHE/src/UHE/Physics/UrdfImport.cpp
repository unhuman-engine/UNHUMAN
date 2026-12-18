#include "uhepch.h"
#include "UHE/Physics/UrdfImport.h"
#include <charconv>
#include <cmath>
#include <fstream>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/quaternion.hpp>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include "UHE/AssetsManager/AssetImport.h"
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
    glm::dvec3 Size{0.0}; ///< box: full lengths along x, y and z
    double Radius = 0.0;  ///< sphere and cylinder
    double Length = 0.0;  ///< cylinder, along z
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

bool Fail(std::string& error, const Xml::Element& at, const std::string& message)
{
    error = "line " + std::to_string(at.Line) + ": " + message;
    return false;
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
            return true;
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

/// The collider of \p shape, in its link's space; returns the shape's centre there.
glm::vec3 AddCollider(Entity entity, const Shape& shape)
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
            break;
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
        default: // fixed: floating and planar joints are never built
            component.Type = Joint3DComponent::JointType::Fixed;
            break;
    }
}

struct VisualFile
{
    const Shape* Visual = nullptr;
    int Link = -1;
    std::string EntityName;
    std::filesystem::path Path;
};

/// Writes the visuals before any entity exists, so a file that cannot be written leaves the scene untouched.
bool WriteVisuals(const Robot& robot, const UrdfImportOptions& options, std::vector<VisualFile>& files,
                  std::string& error)
{
    if (options.VisualFolder.empty())
        return true;
    const std::filesystem::path folder = options.VisualFolder / FileStem(robot.Name);
    std::set<std::string> stems;
    for (const int index : robot.Order)
    {
        const Link& link = robot.Links[static_cast<size_t>(index)];
        for (size_t i = 0; i < link.Visuals.size(); ++i)
        {
            const Shape& visual = link.Visuals[i];
            if (visual.Geometry.Type == GeometryType::Mesh)
            {
                UHE_CORE_WARN("URDF '{0}': link '{1}' has a mesh visual, which is not imported", robot.Name, link.Name);
                continue;
            }
            const std::string suffix = link.Visuals.size() > 1 ? " " + std::to_string(i + 1) : std::string();
            std::string stem = FileStem(link.Name + suffix);
            for (int n = 2; !stems.insert(stem).second; ++n)
                stem = FileStem(link.Name + suffix) + "_" + std::to_string(n);

            VisualFile file;
            file.Visual = &visual;
            file.Link = index;
            file.EntityName = visual.Name.empty() ? link.Name + " visual" + suffix : visual.Name;
            file.Path = folder / (stem + ".gltf");
            const PrimitiveShape shape = visual.Geometry.Type == GeometryType::Box      ? PrimitiveShape::Cube
                                         : visual.Geometry.Type == GeometryType::Sphere ? PrimitiveShape::Sphere
                                                                                        : PrimitiveShape::Cylinder;
            if (!WritePrimitiveGltf(file.Path, shape, visual.Color, 0.6f, &error))
                return false;
            files.push_back(std::move(file));
        }
    }
    return true;
}

/// A child of the link's entity, scaled from the unit shape WritePrimitiveGltf wrote.
void AddVisual(Scene& scene, Entity linkEntity, const VisualFile& file, const UrdfImportOptions& options)
{
    Entity entity = scene.CreateEntity(file.EntityName);
    scene.ReparentEntity(entity, linkEntity);
    const ShapeGeometry& geometry = file.Visual->Geometry;
    SetLocalPose(entity, glm::vec3(ZUpToEngine(file.Visual->Origin.Position)),
                 ZUpToEngine(file.Visual->Origin.Rotation));
    auto& transform = entity.GetComponent<TransformComponent>();
    if (geometry.Type == GeometryType::Box)
        transform.Scale = glm::abs(glm::vec3(ZUpToEngine(geometry.Size)));
    else if (geometry.Type == GeometryType::Sphere)
        transform.Scale = glm::vec3(static_cast<float>(2.0 * geometry.Radius));
    else
        transform.Scale = glm::vec3(2.0 * geometry.Radius, geometry.Length, 2.0 * geometry.Radius);

    auto& model = entity.AddComponent<Model3DComponent>();
    model.ModelPath = MakeAssetRelativePath(file.Path, options.AssetRoot);
    RD3d::ModelLoadOptions load;
    load.upload = Renderer::HasDevice();
    model.IsLoaded = model.ModelData->loadModel(file.Path, load);
}

Entity Build(Scene& scene, const Robot& robot, const UrdfImportOptions& options, const std::vector<VisualFile>& visuals)
{
    const size_t count = robot.Links.size();
    const Link& rootLink = robot.Links[static_cast<size_t>(robot.Root)];
    const bool fixedBase = options.FixedBase || rootLink.Name == "world";

    std::vector<Pose> world(count);
    std::vector<bool> anchored(count, false); // welded to a fixed base through fixed joints only
    std::vector<const Shape*> colliders(count, nullptr);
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

        for (const Shape& shape : link.Collisions)
        {
            if (shape.Geometry.Type == GeometryType::Mesh)
                UHE_CORE_WARN("URDF '{0}': link '{1}' has a mesh collision, which is not imported", robot.Name,
                              link.Name);
            else if (colliders[i] != nullptr)
                UHE_CORE_WARN("URDF '{0}': link '{1}' has more than one collision; an entity has one collider, so "
                              "only the first is imported",
                              robot.Name, link.Name);
            else
                colliders[i] = &shape;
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
                shapeCentre = AddCollider(entity, *colliders[i]);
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
        if (joint->Type == JointType::Planar)
        {
            UHE_CORE_WARN("URDF '{0}': joint '{1}' is planar, which Jolt joints cannot express; '{2}' moves freely",
                          robot.Name, joint->Name, link.Name);
            continue;
        }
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
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(urdf, ec);
    if (ec)
    {
        error = "cannot read '" + urdf.string() + "': " + ec.message();
        return {};
    }
    // Checked before reading: the file is untrusted and could be any size.
    if (size > limits.MaxBytes)
    {
        error = file + ": " + std::to_string(size) + " bytes; the limit is " + std::to_string(limits.MaxBytes);
        return {};
    }
    std::string text(static_cast<size_t>(size), '\0');
    std::ifstream in(urdf, std::ios::binary);
    in.read(text.data(), static_cast<std::streamsize>(size));
    if (!in)
    {
        error = "cannot read '" + urdf.string() + "'";
        return {};
    }

    std::string message;
    const std::optional<Xml::Element> document = Xml::Parse(text, message, limits);
    Robot robot;
    std::vector<VisualFile> visuals;
    if (!document || !ReadRobot(*document, robot, message) || !WriteVisuals(robot, options, visuals, message))
    {
        error = file + ": " + message;
        return {};
    }
    return Build(scene, robot, options, visuals);
}
} // namespace UHE::Physics
