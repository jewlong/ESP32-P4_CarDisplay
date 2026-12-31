package com.apillar.navstreamer;

interface INavUserService {
    void startSession(int width, int height, int dpi, boolean screenOff);
    void setPhysicalScreenOff(boolean off);
    void launchGoogleMaps();
    void stopSession();
    String getStatusJson();
    void destroy();
}
