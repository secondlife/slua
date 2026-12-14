default
{
    link_message(integer sender, integer num, string str, key id)
    {
        llOwnerSay("link:" + (string)sender + ":" + (string)num + ":" + str + ":" + (string)id);
    }

    touch_start(integer num_detected)
    {
        llOwnerSay("touch:" + (string)num_detected + ":" + llDetectedName(0) + ":" + (string)llDetectedTouchFace(0));
    }
}
