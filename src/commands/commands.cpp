#include "commands.h"
#include "pproto/commands/pool.h"

namespace pproto {
namespace command {

REGISTRY_PPROTO_COMMAND(SlaveAuth,         "465b7f57-b261-404c-b9bd-6bfda90f3fce", SINGLPROC)
REGISTRY_PPROTO_COMMAND(ConfSync,          "39cb6323-f283-478c-8be5-9ba4643f0c2f", SINGLPROC)
REGISTRY_PPROTO_COMMAND(TimelimitSync,     "518bf145-3808-472c-9861-00f5368b1062", SINGLPROC)
REGISTRY_PPROTO_COMMAND(UserTriggerSync,   "a18364ae-aa4f-40bd-a18b-49fe1f0bdc40", SINGLPROC)
REGISTRY_PPROTO_COMMAND(DeleteDelaySync,   "6762a2f1-73d1-45ac-8b6c-209d28b492c2", SINGLPROC)
REGISTRY_PPROTO_COMMAND(DeleteDelayAdd,    "4e090310-b857-4323-8db8-35178d8c16a2", SINGLPROC)
REGISTRY_PPROTO_COMMAND(DeleteDelayRemove, "6f40a42a-ee95-4a10-ac94-6ada83f9e0ea", SINGLPROC)
REGISTRY_PPROTO_COMMAND(UserJoinTimeSync,  "0f9b45b3-52ce-4f12-88c7-ef85dbc7cdaf", SINGLPROC)
REGISTRY_PPROTO_COMMAND(WhiteUserSync,     "6d2e1789-c920-4872-b2ed-c4f780a1c6b9", SINGLPROC)
REGISTRY_PPROTO_COMMAND(SpamUserSync,      "b43e1702-8ceb-49a3-b85d-7c0aeeea1dd7", SINGLPROC)
REGISTRY_PPROTO_COMMAND(AntiRaidUsersBan,  "d8789fc2-101f-475e-b8e0-0909f14f3b4c", SINGLPROC)

OBSOLETE_PPROTO_COMMAND(DeleteDelaySync,   "ba7b9f5d-57e9-43d8-af67-a45a0935ce10")

} // namespace command
} // namespace pproto
