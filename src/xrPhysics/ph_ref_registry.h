#pragma once
// Live physics shell holders (CPhysicsShellHolder registers itself for its whole lifetime). A geom's user
// data keeps a raw owner pointer (dxGeomUserData::ph_ref_object) that can outlive the owner: an object
// destroyed while its geometry still takes part in a collision step. The Windows build ignores the stale
// pointer through SEH (__try in PHSimpleCharacterInline.h); elsewhere the owner is checked here first.
class IPhysicsShellHolder;

XRPHYSICS_API void ph_ref_object_register(IPhysicsShellHolder* o);
XRPHYSICS_API void ph_ref_object_unregister(IPhysicsShellHolder* o);
XRPHYSICS_API bool ph_ref_object_alive(IPhysicsShellHolder* o);
