#ifndef VI_AUTOACQ_ACQUISITION_MODE_H
#define VI_AUTOACQ_ACQUISITION_MODE_H

/**
 * @file acquisition_mode.h
 * @brief Acquisition mode shared by the DAQ and live-stream interfaces.
 */

/**
 * @brief Selects how a streaming acquisition is started and stopped.
 */
enum class AcquisitionMode {
    Manual,          ///< Start and stop are issued by the application.
    Pf0StartPf1Stop, ///< PF0 starts acquisition and PF1 stops acquisition.
    Pfp0Gate         ///< PFP0 rising starts, PFP0 falling stops.
};

#endif // VI_AUTOACQ_ACQUISITION_MODE_H
