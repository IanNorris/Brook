# Netlink route messages

Status: outline. Filled in by port task(s): #50 (netlink_route.h), #62 (cutover).

## What it is
To write: the message protocol Linux userland uses to read and change routes and addresses.

## Why an OS cares
To write.

## Data layout or protocol
To cover: nlmsghdr framing and alignment; RTM_* message types; rtattr attributes; which subset Brook answers and how malformed requests are rejected.

## Pitfalls
To write.

## References
- Brook code that implements it: to be linked when the port task lands.
- Specification: to be added by the filling task.
