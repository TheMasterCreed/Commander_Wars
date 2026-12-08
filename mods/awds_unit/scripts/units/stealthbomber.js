STEALTHBOMBER.init = function(unit)
{
    unit.setAmmo1(6);
    unit.setMaxAmmo1(6);
    unit.setWeapon1ID("WEAPON_STEALTHROCKET");

    unit.setAmmo2(0);
    unit.setMaxAmmo2(0);
    unit.setWeapon2ID("");

    unit.setVisionHigh(999);
    unit.setFuel(60);
    unit.setMaxFuel(60);
    unit.setBaseMovementPoints(6);
    unit.setMinRange(1);
    unit.setMaxRange(1);
    unit.setVision(4);
};
STEALTHBOMBER.getBaseCost = function()
{
    return 24000;
};
STEALTHBOMBER.getDawnFuelUpkeep = function(unit, position, hidden, map)
{
    var fuelCosts = 5;
    if (hidden)
    {
        fuelCosts += 3;
    }
    fuelCosts = fuelCosts + unit.getFuelCostModifier(position, fuelCosts);
    if (fuelCosts < 0)
    {
        fuelCosts = 0;
    }
    return fuelCosts;
};
STEALTHBOMBER.startOfTurn = function(unit, map)
{
    unit.setFuel(unit.getFuel() - unit.getDawnFuelUpkeep(Qt.point(unit.getX(), unit.getY()), unit.getHidden()));
};
STEALTHBOMBER.dawnFuelQuoteHandler = STEALTHBOMBER.startOfTurn;
STEALTHBOMBER.dawnFuelQuoteGetter = STEALTHBOMBER.getDawnFuelUpkeep;
STEALTHBOMBER.buildedUnit = function(unit, player, map)
{
};
