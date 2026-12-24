#ifndef ZMHT_UPGRADE_NETWORK_H
#define ZMHT_UPGRADE_NETWORK_H

/* UDP 39009 advertises these four ports in order. File chunks use 9005. */
#define UPGRADE_COMMAND_PORT  9005
#define UPGRADE_RESPONSE_PORT 9006
#define UPGRADE_EVENT_PORT    9007
#define UPGRADE_RESERVED_PORT 9008

/* One maintenance listener group, independent of the CAN connection slots.
 * Start after manager initialization. Stop and join before stopping the manager. */
int upgrade_network_start(void);
void upgrade_network_stop(void);

#endif
