/*
 * The headless simulation as a C API: what a language binding (the Python
 * package in python/uhe, a ROS node, a test in another language) loads from
 * libUHE to drive a scene with no window and no GPU.
 *
 * Plain C, no engine headers, so a binding can mirror it without a compiler.
 * Every function runs on the calling thread and must be called from one
 * thread at a time: the script VM and the scenes are not thread-safe.
 *
 * Entities are named by their UUID (IDComponent), which survives
 * uhe_reset and scene copies; 0 is never an entity.
 *
 * Unless stated otherwise a function returns 0 on success and -1 on failure,
 * and uhe_last_error() then says why.
 */
#ifndef UHE_SIM_API_H
#define UHE_SIM_API_H

#include <stdint.h>

#if defined(_WIN32)
    #ifdef UHE_BUILD_DLL
        #define UHE_SIM_API __declspec(dllexport)
    #else
        #define UHE_SIM_API __declspec(dllimport)
    #endif
#else
    #define UHE_SIM_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct UheSession UheSession;

/* Bumped whenever a signature or a layout below changes. */
#define UHE_SIM_API_VERSION 1
UHE_SIM_API int uhe_api_version(void);

/*
 * Starts physics and the script VM. Call once before anything else; more
 * calls do nothing. library_path is where libUHE was loaded from (or any
 * path inside the engine's folders): the engine finds its own assets by
 * walking up from it.
 */
UHE_SIM_API int uhe_init(const char* library_path);
/* Stops physics and the script VM; uhe_init starts them again. Close every session first. */
UHE_SIM_API void uhe_shutdown(void);
/* Why the last failing call on this thread failed. Cleared by every call that can fail. */
UHE_SIM_API const char* uhe_last_error(void);

/*
 * Plays a project's scene. scene is relative to the project folder, or NULL
 * for the project's StartScene. Returns NULL on failure.
 */
UHE_SIM_API UheSession* uhe_open(const char* project_dir, const char* scene, uint64_t seed);
UHE_SIM_API void uhe_close(UheSession* session);

/* Advances whole fixed ticks. Forces and torques added before apply to the first of them only. */
UHE_SIM_API int uhe_step(UheSession* session, uint32_t ticks);
/* Starts again from the scene as opened, at tick 0, with a new seed. */
UHE_SIM_API int uhe_reset(UheSession* session, uint64_t seed);

UHE_SIM_API uint64_t uhe_tick(const UheSession* session);
UHE_SIM_API double uhe_fixed_step(const UheSession* session);
/* Same scene, seed and inputs: same hash. */
UHE_SIM_API uint64_t uhe_state_hash(const UheSession* session);

/* The entity called name; failing when there is none or more than one. */
UHE_SIM_API int uhe_find(UheSession* session, const char* name, uint64_t* entity);

/*
 * A body's state after the last tick, world space, the engine's Y-up axes:
 * position[3], rotation quaternion (x, y, z, w)[4], linear velocity[3] (m/s),
 * angular velocity[3] (rad/s), in that order: 13 floats.
 */
UHE_SIM_API int uhe_body_state(UheSession* session, uint64_t entity, float out[13]);
/* A world-space force (N) or torque (N·m) for the next tick. */
UHE_SIM_API int uhe_apply_force(UheSession* session, uint64_t entity, float x, float y, float z);
UHE_SIM_API int uhe_apply_torque(UheSession* session, uint64_t entity, float x, float y, float z);
/* Teleports the body to pose[7] = position[3], rotation quaternion[4] (x, y, z, w), world space. */
UHE_SIM_API int uhe_set_body_pose(UheSession* session, uint64_t entity, const float pose[7]);
/* Sets velocity[6] = linear[3] (m/s), angular[3] (rad/s), world space. */
UHE_SIM_API int uhe_set_body_velocity(UheSession* session, uint64_t entity, const float velocity[6]);
/*
 * Domain randomization, until the next uhe_reset: a dynamic body's mass (kg,
 * inertia scaled with it), a body's friction (>= 0) and restitution (0 to 1),
 * the world's gravity (m/s^2, which the IMUs follow).
 */
UHE_SIM_API int uhe_set_body_mass(UheSession* session, uint64_t entity, float mass);
UHE_SIM_API int uhe_set_body_friction(UheSession* session, uint64_t entity, float friction);
UHE_SIM_API int uhe_set_body_restitution(UheSession* session, uint64_t entity, float restitution);
UHE_SIM_API int uhe_set_gravity(UheSession* session, float x, float y, float z);
/* An IMU fixed to the body, body frame: specific force[3] (m/s^2, +9.81 up at rest), angular velocity[3]. */
UHE_SIM_API int uhe_imu(UheSession* session, uint64_t entity, float out[6]);

/*
 * A ray from the entity along a direction in its own frame, past its own
 * body. Returns 1 on a hit (distance and, when not NULL, the entity hit;
 * 0 for a body with no entity), 0 when nothing is within max_distance, -1 on
 * failure.
 */
UHE_SIM_API int uhe_raycast(UheSession* session, uint64_t entity, float dx, float dy, float dz, float max_distance,
                            float* distance, uint64_t* hit_entity);

/*
 * A scanning range finder on the entity, past its own body, in its frame
 * (forward -Z, up +Y; angles in radians). `beams` azimuths from -fov/2 to
 * +fov/2, counter-clockwise seen from above; a fov of 2*pi or more is a full
 * turn starting behind, with no beam repeated. `channels` elevations from
 * min_elevation to max_elevation. ranges[beams * channels] is filled a
 * channel at a time from the lowest; a beam that hits nothing reads
 * max_range. Returns how many beams hit, -1 on failure.
 */
UHE_SIM_API int uhe_lidar(UheSession* session, uint64_t entity, uint32_t beams, float fov, uint32_t channels,
                          float min_elevation, float max_elevation, float max_range, float* ranges);

/* Joint motors: mode 0 off, 1 velocity (rad/s or m/s), 2 position (rad or m). */
UHE_SIM_API int uhe_set_joint_motor(UheSession* session, uint64_t entity, int mode, float target, float max_force);
/* The joint's encoder after the last tick: position, velocity. */
UHE_SIM_API int uhe_joint_state(UheSession* session, uint64_t entity, float out[2]);

/* Pauses or resumes the entity's Lua script, e.g. to take a vehicle over from its built-in controller. */
UHE_SIM_API int uhe_set_script_enabled(UheSession* session, uint64_t entity, int enabled);

#ifdef __cplusplus
}
#endif

#endif
