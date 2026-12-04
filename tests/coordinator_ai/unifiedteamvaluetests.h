#pragma once

namespace UnifiedTeamValueTests
{
    using ExpectFn = void (*)(bool, const char *);

    void run(ExpectFn expect);
}
