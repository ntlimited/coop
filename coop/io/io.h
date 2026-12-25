#pragma once

#include "accept.h"
#include "batch.h"
#include "buf_lease.h"
#include "close.h"
#include "connect.h"
#include "fsync.h"
#include "open.h"
#include "poll.h"
#include "read.h"
#include "read_file.h"
#include "recv.h"
#include "resolve.h"
#include "rw_flags.h"
#include "send.h"
#include "sendfile.h"
#include "splice.h"
#include "stream.h"
#include "shutdown_on_kill.h"
#include "write.h"
#include "writev.h"

// coop::io offers a very direct abstraction for blocking i/o and its user facing unit is the
// Descriptor, which wraps a file descriptor. Methods are made available as e.g. coop::io::Recv
// with various parameter overloads, starting with a near carbon copy of the 'real' version
// replacing the fd with a Descriptor.
//
// A lower-level API is available through Handle, which allows doing things like submitting
// multiple operations from a single context and compositional mechanics using coordinators.
//
