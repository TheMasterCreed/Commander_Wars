#pragma once

namespace V422RegressionTests
{
    using ExpectFn = void (*)(bool, const char *);

    void run(ExpectFn expect);
}
