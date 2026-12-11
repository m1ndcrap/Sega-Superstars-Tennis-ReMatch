// meshoptimizer library (version and license: meshoptimizer.h)
#include "meshoptimizer.h"

void meshopt_setAllocator(void *(MESHOPTIMIZER_ALLOC_CALLCONV *allocate)(size_t), void(MESHOPTIMIZER_ALLOC_CALLCONV *deallocate)(void *))
{
	meshopt_Allocator::Storage::allocate = allocate;
	meshopt_Allocator::Storage::deallocate = deallocate;
}