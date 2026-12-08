var Constructor = function()
{
    
    this.canBePerformed = function(action, map)
    {
        var unit = action.getTargetUnit();
        var actionTargetField = action.getActionTarget();
        var targetField = action.getTarget();
        if (ACTION.isEmptyFieldAndHasNotMoved(action, unit, actionTargetField, targetField, map))
        {
            var building = action.getMovementBuilding();
            if ((building !== null) &&
                (launchBuildings(map).indexOf(building.getBuildingID()) >= 0))
            {
                return true;
            }
        }
        return false;
    };

    this.getMissileBuildings = function(map)
    {
        return ["SILO_ROCKET"];
    };

    this.getActionText = function(map)
    {
        return qsTr("Missile");
    };
    this.getIcon = function(map)
    {
        return "missile_icon";
    };
    this.getStepCursor = function(action, cursorData, map)
    {
        cursorData.setCursor("cursor+missile");
        cursorData.setXOffset(- map.getImageSize() * 2);
        cursorData.setYOffset(- map.getImageSize() * 2);
        cursorData.setScale(2);
    };
    this.getStepData = function(action, data, map)
    {
        data.setAllFields(true);
        data.setShowZData(false);
    };
    this.getStepInputType = function(action, map)
    {
        return "FIELD";
    };

    this.isFinalStep = function(action, map)
    {
        if (action.getInputStep() === 1)
        {
            return true;
        }
        else
        {
            return false;
        }
    };
    this.postAnimationUnit = null;
    this.postAnimationTargetX = -1;
    this.postAnimationTargetY = -1;
    this.postAnimationUnitX = -1;
    this.postAnimationUnitY = -1;
    this.perform = function(action, map)
    {
        // we need to move the unit to the target position
        var unit = action.getTargetUnit();
        var animation = Global[unit.getUnitID()].doWalkingAnimation(action, map);
        animation.setEndOfAnimationCall("ACTION_MISSILE", "performLaunchSiloPostAnimation");
        // move unit to target position
        Global[unit.getUnitID()].moveUnit(unit, action, map);
        // disable unit commandments for this turn
        unit.setHasMoved(true);

        action.startReading();
        // read action data
        ACTION_MISSILE.postAnimationTargetX = action.readDataInt32();
        ACTION_MISSILE.postAnimationTargetY = action.readDataInt32();
        ACTION_MISSILE.postAnimationUnit = unit;

        // achievements
        var player = map.getCurrentPlayer();
        if (player.getBaseGameInput().getAiType() === GameEnums.AiTypes_Human)
        {
            ACHIEVEMENT_CAPTURED_BUILDING.siloFired();
        }
    };
    this.performLaunchSiloPostAnimation = function(postAnimation, map)
    {
        // replace silo with rocket with
        ACTION_MISSILE.postAnimationUnit.getTerrain().loadBuilding("SILO");
        var animation = GameAnimationFactory.createAnimation(map, ACTION_MISSILE.postAnimationUnit.getX() - 1, ACTION_MISSILE.postAnimationUnit.getY() - 7, 30);
        animation.addSprite("silo+launch", map.getImageSize() / 4, -map.getImageSize() / 2, 0, 2, 0);
        animation.setSound("missile_launch.wav");
        animation.setEndOfAnimationCall("ACTION_MISSILE", "performPostAnimation");
    };

    this.getRadius = function(map)
    {
        return 2;
    };
    this.getDamage = function(map)
    {
        return 3;
    };
    function launchBuildings(map)
    {
        var buildings = ACTION_MISSILE.getMissileBuildings(map);
        return Array.isArray(buildings) ? buildings.filter(id => typeof id === "string") : [];
    }
    Object.defineProperty(this, "getMissileLaunchBuildings", { value: launchBuildings });
    // Mods may supply the individual rule hooks. Prediction and execution
    // share this normalized aggregate through the same action object.
    Object.defineProperty(this, "getRuleParameters", { value: function(map)
    {
        function validInt(value)
        {
            return Number.isInteger(value) && value >= 0 && value <= 2147483647;
        }
        var radius = ACTION_MISSILE.getRadius(map);
        var damage = ACTION_MISSILE.getDamage(map);
        var diameter = Math.max(0, map.getMapWidth() + map.getMapHeight() - 2);
        return {
            radius: Math.min(validInt(radius) ? radius : 2, diameter),
            damage: validInt(damage) ? damage : 3,
            buildings: launchBuildings(map)
        };
    }});

    this.performPostAnimation = function(postAnimation, map)
    {
        var rules = ACTION_MISSILE.getRuleParameters(map);
        var radius = rules.radius;
        var damage = rules.damage;
        var targetX = ACTION_MISSILE.postAnimationTargetX;
        var targetY = ACTION_MISSILE.postAnimationTargetY;
        var specialDestruction = map.getGameRules().getSpecialDestruction();
        function hit(x, y)
        {
            var unit = map.getTerrain(x, y).getUnit();
            if (unit !== null)
            {
                var hp = unit.getHpRounded() - damage;
                unit.setHp(!specialDestruction && hp <= 0.1 ? 0.1 : hp);
                if (unit.getHp() <= 0)
                {
                    unit.killUnit();
                }
            }
        }
        // Visit the same rings as getCircle, clipping each diagonal to the map.
        function hitSegment(x, y, dx, dy, length)
        {
            var xMax = map.getMapWidth() - 1;
            var yMax = map.getMapHeight() - 1;
            var first = Math.max(1, dx > 0 ? -x : x - xMax, dy > 0 ? -y : y - yMax);
            var last = Math.min(length, dx > 0 ? xMax - x : x, dy > 0 ? yMax - y : y);
            for (var step = first; step <= last; ++step)
            {
                hit(x + step * dx, y + step * dy);
            }
        }
        if (damage > 0 && map.onMap(targetX, targetY))
        {
            hit(targetX, targetY);
            for (var ring = 1; ring <= radius; ++ring)
            {
                hitSegment(targetX - ring, targetY, 1, 1, ring);
                hitSegment(targetX, targetY + ring, 1, -1, ring);
                hitSegment(targetX + ring, targetY, -1, -1, ring);
                hitSegment(targetX, targetY - ring, -1, 1, ring);
            }
        }
        var animation = GameAnimationFactory.createAnimation(map, ACTION_MISSILE.postAnimationTargetX - radius, ACTION_MISSILE.postAnimationTargetY - radius - 2, 50);
        animation.addSprite("silo+impact", -4, map.getImageSize(), 0, 2, 0);
        animation.setSound("missle_explosion.wav");
        ACTION_MISSILE.postAnimationTargetX = -1;
        ACTION_MISSILE.postAnimationTargetY = -1;
        ACTION_MISSILE.postAnimationUnit = null;
    };
    this.getName = function()
    {
        return qsTr("Missile");
    };
    this.getDescription = function()
    {
        return qsTr("Launches a missile from a silo at the target area. The missile deals massive damage to all units in the area of effect.");
    };
}

Constructor.prototype = ACTION;
var ACTION_MISSILE = new Constructor();
