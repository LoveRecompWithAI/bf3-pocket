#pragma once
#ifndef PPC_CONFIG_H_INCLUDED
#define PPC_CONFIG_H_INCLUDED


#define PPC_IMAGE_BASE 0x82D80000ull
#define PPC_IMAGE_SIZE 0x14E0000ull
#define PPC_CODE_BASE 0x82FC0000ull
#define PPC_CODE_SIZE 0x1026A44ull

#ifdef PPC_INCLUDE_DETAIL
#include "ppc_detail.h"
#endif

#endif
