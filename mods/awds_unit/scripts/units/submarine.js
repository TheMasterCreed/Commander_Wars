SUBMARINE.init = function(unit)
{
    unit.setAmmo1(6);
    unit.setMaxAmmo1(6);
    unit.setWeapon1ID("WEAPON_TORPEDO");

    unit.setAmmo2(0);
    unit.setMaxAmmo2(0);
    unit.setWeapon2ID("");

    unit.setFuel(70);
    unit.setMaxFuel(70);
    unit.setBaseMovementPoints(6);
    unit.setMinRange(1);
    unit.setMaxRange(1);
    unit.setVision(5);
};
SUBMARINE.getBaseCost = function()
{
    return 20000;
};
SUBMARINE.getDawnFuelUpkeep = function(unit, position, hidden, map)
{
    var fuelCosts = 1 + unit.getFuelCostModifier(position, 1);
    if (hidden)
    {
        fuelCosts += 4;
    }
    if (fuelCosts < 0)
    {
        fuelCosts = 0;
    }
    return fuelCosts;
};
SUBMARINE.startOfTurn = function(unit, map)
{
    unit.setFuel(unit.getFuel() - unit.getDawnFuelUpkeep(Qt.point(unit.getX(), unit.getY()), unit.getHidden()));
};
SUBMARINE.dawnFuelQuoteHandler = SUBMARINE.startOfTurn;
SUBMARINE.dawnFuelQuoteGetter = SUBMARINE.getDawnFuelUpkeep;
SUBMARINE.buildedUnit = function(unit, player, map)
{
};
