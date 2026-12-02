arenaTest.armWatchdog("capture acceleration probe", 120000);
// Finishing a capture one turn sooner must earn exactly one turn of income, however close the enemy is.
var captureAccelerationResult = arenaTest.runOperation("captureAcceleration", null, {});
var captureAccelerationSaved = arenaTest.writeJsonResult("capture-acceleration.json", captureAccelerationResult);
if (captureAccelerationResult.ok && captureAccelerationSaved)
{
    arenaTest.finish(0);
}
else
{
    GameConsole.print("ARENA_CAPTURE_ACCELERATION:" + captureAccelerationResult.violations + " violations, ruleHolds " + captureAccelerationResult.ruleHolds, 3);
    arenaTest.finish(4);
}
