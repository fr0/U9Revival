#pragma once

namespace u9r::rest_trace {

void install();  // From DllMain; [Debug] TraceRest.
void frame();    // Once per frame.

}  // namespace u9r::rest_trace
