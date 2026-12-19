#include "src/Runtime/ProductComposition.h"

#include "src/PerformanceProductExtension.h"

void RegisterBuiltInProductExtensions() {
    PerformanceProduct::RegisterExtension();
}
